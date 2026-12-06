#include "file_send_source.h"
#include <atomic>

namespace chast {
namespace {
struct SourceLifetime {
    std::weak_ptr<FileSendCleanup> task;
    std::shared_ptr<ControlCleanupFileAccessJournal> access_record;
    std::shared_ptr<IObservedFileAccess> access;
    std::shared_ptr<ControlCleanupBarrierJournal> barrier;
    std::shared_ptr<ControlCleanupFileAccessScopeJournal> scope_record;
    std::shared_ptr<IObservedFileAccessScope> scope;
    std::shared_ptr<ControlCleanupFileJournal> file_record;
    std::shared_ptr<IObservedFileObject> file;
    std::shared_ptr<ControlCleanupSourceJournal> source_record;
    std::atomic<bool> done{false};
    std::atomic<bool> construction_finished{false};
    std::mutex mutex;
    FileCleanupStatus status() const {
        FileCleanupStatus s; const auto original = task.lock();
        s.observed = true; s.resource = "durable_file_source";
        if (original) { const auto base = original->original_status(); s.transfer_id = base.transfer_id; s.name = base.name; s.cleanup_requested = base.cleanup_requested; }
        else s.cleanup_requested = done;
        s.calls_drained = s.file_closed = s.hash_closed = s.access_released = s.artifacts_resolved = done;
        s.disposition = FileCleanupDisposition::NoFiles; return s;
    }
    bool retry() {
        if (!construction_finished) return false;
        std::unique_lock lock(mutex, std::try_to_lock); if (!lock.owns_lock()) return false; if (done) return true;
        const auto original = task.lock(); if (!original || !original->original_status().cleanup_requested) return false;
        std::string error;
        if (source_record) { source_record->begin_retirement(&error); source_record->retry(&error); }
        if (barrier) { barrier->seal(); barrier->poll(&error); }
        if (scope_record) { scope_record->begin_retirement(&error); if (scope) scope_record->complete_retirement(scope->cleanup(), &error); else scope_record->retire_unused(&error); }
        if (file_record) { file_record->begin_retirement(&error); if (file) file_record->complete_retirement(file->cleanup(), &error); else file_record->retire_unused(&error); }
        if (access_record) { access_record->begin_retirement(&error); if (access) { access->close_admission(); access_record->complete_retirement(access->cleanup(), &error); } else access_record->retire_unused(&error); }
        done = (!source_record || source_record->verified()) && (!barrier || barrier->verified()) && (!scope_record || scope_record->verified()) &&
            (!file_record || file_record->verified()) && (!access_record || access_record->verified());
        if (done) { file.reset(); scope.reset(); access.reset(); }
        return done;
    }
};
}
std::shared_ptr<FileReader> open_durable_file_source(const std::shared_ptr<ControlCleanupAdmission>& admission,
    const std::shared_ptr<FileSendCleanup>& task, const std::filesystem::path& path, std::shared_ptr<void> token, std::string* error,
    FileAccessApiProvider access_api, FileAccessScopeApiProvider scope_api, FileObjectApiProvider file_api, uint64_t* modified_time) {
    if (modified_time) *modified_time = 0;
    if (!admission || !task) { if (error) *error = "source has no original durable admission/task"; return {}; }
    auto lifetime = std::make_shared<SourceLifetime>(); lifetime->task = task;
    struct Construction { std::shared_ptr<SourceLifetime> lifetime; ~Construction() { lifetime->construction_finished = true; } } construction{lifetime};
    task->add(FileCleanupObservation([lifetime] { return lifetime->status(); }, [lifetime] { return lifetime->retry(); }));
    FileAccessObserver access_observer;
    if (!admission->prepare_file_access(access_observer, lifetime->access_record, error)) return {};
    lifetime->access = create_observed_file_access(std::move(token), access_observer, error, std::move(access_api));
    if (!lifetime->access || !lifetime->access->ready() || !admission->accept_file_access(lifetime->access_record, lifetime->access, error)) return {};
    const auto id = task->original_status().transfer_id;
    if (!admission->prepare_cleanup_barrier(ControlCleanupResourceKind::FileSource, id, [task] { return task->original_exit_proof(); }, lifetime->barrier, error)) return {};
    auto borrow = admission->borrow_file_access(lifetime->access_record, lifetime->access, lifetime->barrier, error);
    if (!borrow || !borrow->ready()) return {};
    FileAccessScopeObserver scope_observer;
    if (!admission->prepare_file_access_scope(borrow, scope_observer, lifetime->scope_record, error)) return {};
    lifetime->scope = create_observed_file_access_scope(borrow, scope_observer, error, std::move(scope_api));
    if (!lifetime->scope || !lifetime->scope->ready() || !admission->accept_file_access_scope(lifetime->scope_record, lifetime->scope, error)) return {};
    std::shared_ptr<FileReader> reader;
    const bool opened = lifetime->scope->run([&](const auto& use, auto* e) {
        FileObjectObserver native; FileSourceObserver logical;
        FileSourceRequest request{id, generate_control_cleanup_id(), path.filename().wstring()};
        if (!admission->prepare_file_source(request, use, native, lifetime->file_record, logical, lifetime->source_record, e)) return false;
        const auto retain = logical.retain_original;
        logical.retain_original = [weak = std::weak_ptr<FileSendCleanup>(task), retain](auto original) {
            const auto task = weak.lock(); if (!task || !retain(original)) return false; task->add_source(std::move(original)); return true;
        };
        lifetime->file = create_observed_file_object(path.parent_path(), FileObjectMode::Source, path.filename().wstring(), native, e, file_api);
        if (!lifetime->file || !lifetime->file->ready()) return false;
        reader = FileReader::open_observed(lifetime->file, logical, e);
        if (reader && modified_time) {
            std::error_code ec; const auto stamp = std::filesystem::last_write_time(path, ec);
            if (!ec) { const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::clock_cast<std::chrono::system_clock>(stamp).time_since_epoch()).count();
                if (seconds > 0) *modified_time = static_cast<uint64_t>(seconds); }
        }
        return reader != nullptr;
    }, error);
    if (!opened) { if (reader) reader->close(nullptr); return {}; }
    return reader;
}
}
