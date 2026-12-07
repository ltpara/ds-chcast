#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include "chast/control_cleanup_admission.h"
#include "chast/clipboard_worker.h"
#include "chast/machine_state_security.h"
#include "test_workdir.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {
using namespace chast;
using Kind = ControlCleanupResourceKind;
int failures = 0;
void check(bool v, const char* text) { std::printf("%s %s\n", v ? "PASS" : "FAIL", text); if (!v) ++failures; }
bool wait(const std::function<bool()>& f) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    while (!f() && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(5)); return f();
}
std::span<const uint8_t> bytes(const char* s) { return {reinterpret_cast<const uint8_t*>(s), std::char_traits<char>::length(s)}; }
struct Directory {
    std::shared_ptr<ControlCleanupDirectoryJournal> record;
    std::shared_ptr<IObservedDirectory> backend;
    std::atomic<unsigned> creates{0}, deletes{0}, closes{0};
};
struct File {
    std::shared_ptr<ControlCleanupFileJournal> record;
    std::shared_ptr<IObservedFileObject> backend;
    FileObjectPreparation preparation;
    std::atomic<uint64_t> handle{0};
    std::atomic<unsigned> opens{0}, writes{0}, publishes{0}, deletes{0}, closes{0}, probes{0};
};
struct Fixture {
    std::filesystem::path base, resources, store;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    std::unique_ptr<ControlCleanupCoordinator> coordinator;
    std::shared_ptr<ControlCleanupAdmission> admission;
    std::shared_ptr<std::atomic<bool>> aggregate = std::make_shared<std::atomic<bool>>(false);
    std::vector<std::shared_ptr<Directory>> directories;
    std::vector<std::shared_ptr<File>> files;
    std::vector<std::shared_ptr<ControlCleanupBarrierJournal>> barriers;
    Fixture(ControlCleanupJournalOptions options = {}, const std::filesystem::path& explicit_base = {}) {
        base = explicit_base.empty() ? chast_test::scratch_directory("staging-lifetime-" + generate_control_cleanup_id()) : explicit_base; if (base.empty()) return;
        resources = base / "resources"; store = base / "journal"; std::filesystem::create_directory(resources);
        context.store.host_id = "staging-lifetime-fixture"; context.store.host_fingerprint = std::string(64, 'a');
        context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2'); context.connection_id = 1;
        context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17; std::string error;
        if (!capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(store.wstring(), &error)) return;
        journal = ControlCleanupJournal::open(store.wstring(), context.store, &error, std::move(options)); if (!journal) return;
        coordinator = std::make_unique<ControlCleanupCoordinator>(journal); auto prepared = coordinator->prepare(context, false);
        admission = std::dynamic_pointer_cast<ControlCleanupAdmission>(prepared.owner); if (!admission || !admission->begin_application().ok()) { admission.reset(); return; }
        for (unsigned n = 2; n <= 13; ++n) { const auto k = static_cast<Kind>(n); if (k == Kind::Transport) continue;
            admission->attach_resource_proof(k, [ready = aggregate, k] { return ControlCleanupProof{true, k != Kind::ClipboardStaging || ready->load(), {static_cast<uint8_t>(k), 7}}; }); }
    }
    std::shared_ptr<ControlCleanupBarrierJournal> barrier(std::function<CleanupBarrierProof()> reader, uint64_t generation = 77) {
        std::shared_ptr<ControlCleanupBarrierJournal> value; std::string error;
        if (!admission || !admission->prepare_cleanup_barrier(Kind::ClipboardStaging, generation, std::move(reader), value, &error)) std::printf("     barrier prepare: %s\n", error.c_str());
        if (value) barriers.push_back(value); return value;
    }
    std::shared_ptr<Directory> directory(const std::shared_ptr<ControlCleanupBarrierJournal>& barrier, const std::shared_ptr<Directory>& parent = {}) {
        auto value = std::make_shared<Directory>(); directories.push_back(value); if (!admission) return value; DirectoryObserver o; std::string error;
        if (!admission->prepare_directory(Kind::ClipboardStaging, o, value->record, &error, parent ? parent->record : nullptr, barrier)) { std::printf("     directory prepare: %s\n", error.c_str()); return value; }
        auto api = [value](const auto& i) -> std::optional<DirectoryResult> {
            if (i.api == DirectoryApi::Create) ++value->creates; if (i.api == DirectoryApi::Delete) ++value->deletes; if (i.api == DirectoryApi::CloseRoot) ++value->closes; return {};
        };
        value->backend = parent ? create_observed_child_directory(std::move(o), &error, api) : create_observed_directory(resources, std::move(o), &error, api);
        if (!value->backend || !value->backend->ready()) std::printf("     directory create: %s\n", error.c_str());
        admission->accept_directory(value->record, value->backend, &error); return value;
    }
    std::shared_ptr<File> file(const std::shared_ptr<Directory>& parent, const std::shared_ptr<ControlCleanupBarrierJournal>& barrier,
        FileObjectMode mode = FileObjectMode::Staging, FileObjectApiProvider override = {}, const std::function<void(FileObjectObserver&)>& adjust = {}) {
        auto value = std::make_shared<File>(); files.push_back(value); if (!admission) return value; FileObjectObserver o; std::string error;
        if (!admission->prepare_file_object(Kind::ClipboardStaging, mode, o, value->record, &error, parent->record, barrier)) { std::printf("     file prepare: %s\n", error.c_str()); return value; }
        const auto prepare = o.prepare_owner; o.prepare_owner = [value, prepare](const auto& p) { value->preparation = p; return prepare(p); }; if (adjust) adjust(o);
        value->backend = create_observed_child_file_object(mode, L"", std::move(o), &error, [value, override](const auto& i) -> std::optional<FileObjectResult> {
            if (i.api == FileObjectApi::Open) ++value->opens; if (i.api == FileObjectApi::Write) ++value->writes; if (i.api == FileObjectApi::Publish) { ++value->publishes; value->handle = i.handle; }
            if (i.api == FileObjectApi::Delete) ++value->deletes; if (i.api == FileObjectApi::Close) ++value->closes; if (i.api == FileObjectApi::Probe) ++value->probes;
            return override ? override(i) : std::optional<FileObjectResult>{};
        });
        if (!value->backend || !value->backend->ready()) std::printf("     file create: %s\n", error.c_str());
        admission->accept_file_object(value->record, value->backend, &error); return value;
    }
    void stop() {
        if (!admission) return; InputCleanupStatus input; input.thread_joined = true;
        QuicTransportCleanupStatus transport; transport.started = transport.permissions_closed = transport.connection_closed = transport.callbacks_drained = transport.streams_closed = true;
        admission->observe_cleanup(input, transport);
    }
    bool finish() { aggregate->store(true); stop(); return coordinator && wait([&] { return coordinator->retained() == 0; }); }
    ~Fixture() { finish(); admission.reset(); coordinator.reset(); files.clear(); directories.clear(); barriers.clear(); journal.reset(); if (!base.empty()) { std::error_code ignored; std::filesystem::remove_all(base, ignored); } }
};
bool publish(const std::shared_ptr<File>& file, const wchar_t* name = L"payload.bin") {
    if (!file->backend || !file->backend->ready()) return false; std::string error; size_t count = 0;
    return file->backend->write(bytes("staged original"), count, &error) && count == 15 && file->backend->flush(&error) && file->backend->publish(name, false, &error);
}
FileObjectResult rename_original(const FileObjectIntent& i, uint64_t parent) {
    struct Rename { BOOLEAN replace; HANDLE parent; ULONG length; WCHAR name[1]; };
    using Set = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
    using Error = ULONG(NTAPI*)(NTSTATUS);
    const auto module = GetModuleHandleW(L"ntdll.dll"); const auto set = reinterpret_cast<Set>(GetProcAddress(module, "NtSetInformationFile"));
    const auto error = reinterpret_cast<Error>(GetProcAddress(module, "RtlNtStatusToDosError"));
    if (!set || !error || i.leaf.size() > 255) throw std::runtime_error("isolated original rename unavailable");
    alignas(Rename) std::array<uint8_t, sizeof(Rename) + 256 * sizeof(wchar_t)> storage{};
    auto* rename = reinterpret_cast<Rename*>(storage.data()); rename->replace = i.replace; rename->parent = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(parent));
    rename->length = static_cast<ULONG>(i.leaf.size() * sizeof(wchar_t)); std::copy(i.leaf.begin(), i.leaf.end(), rename->name); IO_STATUS_BLOCK io{};
    const auto status = set(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(i.handle)), &io, rename, static_cast<ULONG>(sizeof(Rename) + rename->length), static_cast<FILE_INFORMATION_CLASS>(10));
    FileObjectResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.executed = 1; r.values[0] = static_cast<uint32_t>(status);
    r.errors[0] = status < 0 ? error(status) : 0; r.information = io.Information; r.io_status = static_cast<uint32_t>(io.Status); return r;
}
void original_publication_call() {
    Fixture f; struct Calls {
        std::mutex mutex; ClipboardWorker::Cancellation cancellation;
        std::atomic<bool> entered{false}, release{false}, read_closed{false}, read_ok{false}, retired{false};
    }; auto calls = std::make_shared<Calls>();
    auto barrier = f.barrier([calls] {
        ClipboardWorker::Cancellation token; { std::lock_guard lock(calls->mutex); token = calls->cancellation; }
        return CleanupBarrierProof{calls->retired.load(), calls->retired && token.complete() && calls->read_closed,
            {'S','P','C','1',77,static_cast<uint8_t>(calls->retired.load()),static_cast<uint8_t>(calls->read_closed.load()),static_cast<uint8_t>(calls->read_ok.load())}};
    });
    auto root = f.directory(barrier); auto file = f.file(root, barrier);
    if (!publish(file)) { calls->release = calls->read_closed = calls->retired = true; check(false, "staging publication fixture publishes"); return; }
    const auto path = std::filesystem::path(root->backend->path()) / L"payload.bin";
    std::string error;
    check(!file->backend->status().complete() && !file->backend->cleanup().complete() && !file->deletes && !file->closes &&
        !root->backend->cleanup().complete() && !root->deletes && !root->closes,
        "direct native cleanup cannot bypass an unverified lifetime barrier or delete/close the staged original");
    const auto journal_sequence = f.journal->sequence(); FileObjectIntent forbidden; forbidden.object_id = file->record->object_id(); forbidden.sequence = file->backend->status().sequence + 1;
    forbidden.handle = file->handle; forbidden.api = FileObjectApi::Delete; forbidden.cleanup = true;
    check(!file->record->observer().prepare(forbidden) && f.journal->sequence() == journal_sequence,
        "typed journal separately rejects original staged deletion before the lifetime proof is durable");
    const auto copied = f.base / L"copied-by-windows.bin";
    const bool copied_ok = CopyFileW(path.c_str(), copied.c_str(), TRUE) != FALSE;
    std::ifstream copy_bytes(copied, std::ios::binary); const std::string copied_content{std::istreambuf_iterator<char>(copy_bytes), std::istreambuf_iterator<char>()}; copy_bytes.close();
    check(copied_ok && copied_content == "staged original" && !file->deletes && !file->closes,
        "Windows CopyFileW copies the actual published staged file while the original producer and lifetime are still held");
    ClipboardBackend backend; backend.write_files = [calls](const auto& paths) {
        HANDLE reader = CreateFileW(std::filesystem::path(paths[0]).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        std::array<char, 32> output{}; DWORD count = 0;
        calls->read_ok = reader != INVALID_HANDLE_VALUE && ReadFile(reader, output.data(), static_cast<DWORD>(output.size()), &count, nullptr) &&
            std::string(output.data(), count) == "staged original";
        calls->entered = true; while (!calls->release) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        calls->read_closed = reader == INVALID_HANDLE_VALUE || CloseHandle(reader); return calls->read_ok.load();
    };
    auto worker = std::make_unique<ClipboardWorker>(std::move(backend));
    const auto utf8 = path.u8string(); check(worker->WriteFiles(77, {std::string(utf8.begin(), utf8.end())}) && wait([&] { return calls->entered.load(); }) && calls->read_ok,
        "the original serialized publication callback actually opens and reads the staged original file");
    { std::lock_guard lock(calls->mutex); calls->cancellation = worker->CancelAndObserve(); } calls->retired = true;
    worker.reset(); f.stop();
    check(!barrier->verified() && !file->record->verified() && std::filesystem::exists(path) && !file->deletes && !file->closes && !root->deletes && !root->closes,
        "departed worker/admission keep staged bytes and parent while the original cancelled callback and read handle remain held");
    calls->release = true;
    check(wait([&] { return calls->read_closed.load(); }) && f.finish() && barrier->verified() && file->record->verified() && root->record->verified() &&
        file->deletes == 1 && file->closes == 1 && file->probes == 1 && root->deletes == 1 && root->closes == 1 && !std::filesystem::exists(path),
        "only the original callback/read exit and durable barrier confirmation permit staged-file deletion then parent retirement");
    const auto sessions = f.journal->sessions();
    const auto scope = std::find_if(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& r) { return r.id == 16 + static_cast<uint8_t>(Kind::ClipboardStaging); });
    check(scope != sessions[0].resources.end() && scope->retirement_evidence.size() > 4 && std::equal(scope->retirement_evidence.begin(), scope->retirement_evidence.begin() + 4, "CTT2") &&
        sessions[0].verified(), "CTT2 independently binds original directory/file/borrow/barrier and aggregate evidence");
    const auto snapshot = f.journal->store_history(&error);
    const auto barrier_history = snapshot ? ControlCleanupBarrierHistory::read(snapshot, sessions[0].context.session_id,
        barrier->reference().resource, &error) : nullptr;
    check(barrier_history && barrier_history->registrations_complete() && barrier_history->members().size() >= 2 &&
        barrier_history->terminal().size() > 4 && std::equal(barrier_history->terminal().begin(), barrier_history->terminal().begin() + 4, "CBT1") &&
        !barrier_history->evidence().empty(),
        "a sealed source snapshot reconstructs canonical barrier members and its independent CBT1 terminal proof");
}
void independent_generations() {
    Fixture f; auto first = std::make_shared<std::atomic<bool>>(false), second = std::make_shared<std::atomic<bool>>(true);
    auto a = f.barrier([first] { return CleanupBarrierProof{true, first->load(), {'A',77}}; }, 77);
    auto b = f.barrier([second] { return CleanupBarrierProof{true, second->load(), {'B',78}}; }, 78);
    auto root_a = f.directory(a), root_b = f.directory(b); auto file_a = f.file(root_a, a), file_b = f.file(root_b, b);
    if (!publish(file_a) || !publish(file_b)) { first->store(true); check(false, "independent staging generations publish"); return; }
    f.stop(); const bool later_done = wait([&] { return b->verified() && file_b->record->verified() && root_b->record->verified(); });
    check(later_done && !a->verified() && !file_a->record->verified() && !root_a->record->verified() && !file_a->deletes && !root_a->deletes,
        "a later generation's release cannot settle the original generation, and its independent tree still completes");
    first->store(true); check(f.finish() && file_a->deletes == 1 && file_b->deletes == 1, "each original generation deletes its own staged file once after its own barrier");
}
void barrier_faults(ControlCleanupWritePoint point) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) { if (enabled->load() && at == point) { reached->store(true); return false; } return true; };
    Fixture f(options); enabled->store(true); auto barrier = f.barrier([] { return CleanupBarrierProof{true, true, {'U',77}}; });
    check(barrier && reached->load(), "unacknowledged lifetime preparation retains its original logical owner");
    auto root = f.directory(barrier); check(!root->backend && root->creates == 0, "unacknowledged lifetime preparation permits no original directory creation");
    enabled->store(false); check(f.finish() && barrier->verified() && root->record->verified(), "the unused lifetime preparation reconciles before its exact unused native plan settles");
}
void terminal_fault(ControlCleanupWritePoint point, unsigned fail_at) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    auto checkpoints = std::make_shared<std::atomic<unsigned>>(0), reads = std::make_shared<std::atomic<unsigned>>(0);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, checkpoints, point, fail_at](auto at) {
        if (!enabled->load()) return true;
        if (at == point && checkpoints->fetch_add(1) + 1 == fail_at) { reached->store(true); return false; }
        return !(reached->load() && at == ControlCleanupWritePoint::Written);
    };
    Fixture f(options); auto barrier = f.barrier([reads] { ++*reads; return CleanupBarrierProof{true, true, {'R',77}}; });
    auto root = f.directory(barrier); auto file = f.file(root, barrier); if (!publish(file)) { check(false, "terminal lifetime fault fixture publishes"); return; }
    barrier->seal(); enabled->store(true); std::string error;
    check(!barrier->poll(&error) && reached->load() && !barrier->verified() && !file->backend->cleanup().complete() && !file->deletes && !file->closes,
        "Retire/Verify confirmation loss prevents native staged deletion despite an observed original call exit");
    enabled->store(false); check(barrier->poll(&error) && reads->load() == 1 && f.finish() && file->deletes == 1 && file->closes == 1 && root->deletes == 1,
        "original barrier confirmation retries its cached exact proof without reobserving a replacement or repeating native cleanup");
}
void registration_fault(ControlCleanupWritePoint point, unsigned fail_at) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false); auto checkpoints = std::make_shared<std::atomic<unsigned>>(0);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, checkpoints, point, fail_at](auto at) {
        if (!enabled->load()) return true;
        if (at == point && checkpoints->fetch_add(1) + 1 == fail_at) { reached->store(true); return false; } return true;
    };
    Fixture f(options); auto barrier = f.barrier([] { return CleanupBarrierProof{true, true, {'M',77}}; });
    enabled->store(true); auto root = f.directory(barrier);
    check(reached->load() && !root->backend && root->creates == 0, "unacknowledged member intent/result never authorizes its original native factory");
    enabled->store(false); check(f.finish() && barrier->verified() && root->record->verified(), "cached original membership reconciles without substituting another native resource");
}
void foreign_barrier_and_codec() {
    Fixture f, foreign; auto barrier = f.barrier([] { return CleanupBarrierProof{true, true, {'C',77}}; });
    DirectoryObserver o; std::shared_ptr<ControlCleanupDirectoryJournal> denied; std::string error;
    check(!foreign.admission->prepare_directory(Kind::ClipboardStaging, o, denied, &error, {}, barrier), "another admission cannot borrow the original lifetime barrier");
    auto root = f.directory(barrier); auto file = f.file(root, barrier);
    auto p = file->preparation; std::vector<uint8_t> encoded;
    check(p.cleanup_barrier && encode_control_cleanup_file_preparation(p, Kind::ClipboardStaging, encoded, &error) && std::equal(encoded.begin(), encoded.begin() + 4, "CFO3"),
        "CFO3 binds staging mode to its original parent and lifetime resource/nonce");
    p.cleanup_barrier.reset(); check(!encode_control_cleanup_file_preparation(p, Kind::ClipboardStaging, encoded, &error), "staging preparation cannot erase its required lifetime barrier");
    p = file->preparation; p.cleanup_barrier->resource = p.borrowed_parent->child.resource;
    check(!encode_control_cleanup_file_preparation(p, Kind::ClipboardStaging, encoded, &error), "a lifetime resource cannot alias the native child");
    size_t count = 0; check(file->backend->write(bytes("staged original"), count, &error) && file->backend->flush(&error) && !file->backend->publish(L"payload.bin", true, &error) && !file->publishes,
        "staging publication has no replacement authority over an existing final file");
    check(f.finish() && foreign.finish(), "foreign/codec probes preserve the exact original lifetime and unused foreign native plan");
}
void mismatched_factory_barrier() {
    Fixture f; auto a = f.barrier([] { return CleanupBarrierProof{true, true, {'A',77}}; }, 77);
    auto b = f.barrier([] { return CleanupBarrierProof{true, true, {'B',78}}; }, 78); auto root = f.directory(a);
    auto file = f.file(root, a, FileObjectMode::Staging, {}, [b](auto& o) { o.cleanup_barrier = b->reference(); });
    check(file->backend && !file->backend->ready() && file->opens == 0 && !root->backend->status().children_closed,
        "a factory cannot substitute another generation's valid lifetime ref for the retained original file's barrier");
    check(f.finish() && file->record->verified() && file->opens == 0 && file->deletes == 0 && root->deletes == 1,
        "only the original unused file plan and borrow return settle a rejected factory lifetime ref");
}
void failed_but_published() {
    Fixture f; auto barrier = f.barrier([] { return CleanupBarrierProof{true, true, {'F',77}}; }); auto root = f.directory(barrier);
    std::shared_ptr<File> file;
    file = f.file(root, barrier, FileObjectMode::Staging, [&](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api != FileObjectApi::Publish) return {};
        auto r = rename_original(i, file->preparation.borrowed_parent->root.handle);
        if (static_cast<int32_t>(r.values[0]) < 0) throw std::runtime_error("isolated publication failed before uncertain return");
        r.values[0] = r.io_status = 0xc00000b5; r.errors[0] = ERROR_SEM_TIMEOUT; r.information = 0; return r;
    });
    if (!file->backend || !file->backend->ready()) { check(false, "uncertain staging fixture opens"); return; }
    size_t count = 0; std::string error; file->backend->write(bytes("staged original"), count, &error); file->backend->flush(&error);
    const auto path = std::filesystem::path(root->backend->path()) / L"payload.bin";
    check(!file->backend->publish(L"payload.bin", false, &error) && error.find(std::to_string(ERROR_SEM_TIMEOUT)) != std::string::npos &&
        file->backend->status().publication_observed && file->backend->status().published && std::filesystem::exists(path) && !file->backend->cleanup().complete() && !file->deletes,
        "failed staging rename keeps its original error and independently observes final ownership without deleting before the lifetime barrier");
    check(f.finish() && !std::filesystem::exists(path) && file->deletes == 1 && file->closes == 1 && file->probes == 1 && root->deletes == 1,
        "after the original barrier, staging probes the observed final path and completes its original deletion");
}
void pending_namespace_and_replacement(bool replacement) {
    Fixture f; auto barrier = f.barrier([] { return CleanupBarrierProof{true, true, {'D',77}}; }); auto root = f.directory(barrier);
    std::filesystem::path path; bool inserted = false; uint64_t original_handle = 0;
    auto file = f.file(root, barrier, FileObjectMode::Staging, [&](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api == FileObjectApi::Publish) original_handle = i.handle;
        if (replacement && i.api == FileObjectApi::Probe && !inserted) { inserted = true; std::ofstream out(path); out << "fixture replacement"; }
        return {};
    });
    if (!publish(file)) { check(false, "pending staging namespace fixture publishes"); return; }
    path = std::filesystem::path(root->backend->path()) / L"payload.bin"; HANDLE duplicate = nullptr;
    if (!replacement && !DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(original_handle)), GetCurrentProcess(), &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        check(false, "isolated staging duplicate opens"); return;
    }
    barrier->seal(); std::string error; check(barrier->poll(&error), "original staging drain barrier confirms before namespace probe");
    const auto state = file->backend->cleanup();
    if (!replacement) {
        check(!state.complete() && state.delete_accepted && state.file_closed && !state.namespace_resolved && file->deletes == 1 && file->closes == 1 && root->deletes == 0,
            "accepted staged deletion and original close do not prove namespace removal while an actual duplicate file handle remains open");
        check(CloseHandle(duplicate) != FALSE && f.finish() && file->deletes == 1 && file->closes == 1 && file->probes >= 2 && !std::filesystem::exists(path),
            "after the duplicate actually closes, only the original final-path probe retries and parent retirement proceeds");
    } else {
        check(state.complete() && file->record->complete_retirement(state, &error) && file->record->verified() && std::filesystem::exists(path),
            "a different final-path identity proves the original staged file is gone while preserving the replacement");
        f.stop(); check(!wait([&] { return root->record->verified(); }) && root->closes == 0 && std::filesystem::exists(path),
            "an unrelated replacement makes the parent nonempty and cannot be erased by the completed staged-file proof");
        std::ifstream contents(path); std::string actual; std::getline(contents, actual); contents.close();
        check(actual == "fixture replacement" && std::filesystem::remove(path) && f.finish() && file->deletes == 1 && file->closes == 1,
            "only independent removal of the test-owned replacement permits the original parent to finish");
    }
}
void native_confirmation_loss(ControlCleanupWritePoint point, FileObjectApi api, bool result) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    auto armed = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) {
        if (enabled->load() && at == point) { reached->store(true); return false; } return true;
    };
    Fixture f(options); auto barrier = f.barrier([] { return CleanupBarrierProof{true, true, {'N',77}}; }); auto root = f.directory(barrier);
    auto file = f.file(root, barrier, FileObjectMode::Staging, {}, [enabled, armed, api, result](auto& o) {
        if (result) { const auto complete = o.complete; o.complete = [enabled, armed, api, complete](const auto& r) { if (r.api == api && !armed->exchange(true)) enabled->store(true); return complete(r); }; }
        else { const auto prepare = o.prepare; o.prepare = [enabled, armed, api, prepare](const auto& i) { if (i.api == api && !armed->exchange(true)) enabled->store(true); return prepare(i); }; }
    });
    if (!file->backend || !file->backend->ready()) { check(false, "native staging confirmation fixture opens"); return; }
    if (api == FileObjectApi::Publish) check(!publish(file) && reached->load(), "unacknowledged staging publish retains the exact original intent or returned rename");
    else {
        if (!publish(file)) { check(false, "native cleanup confirmation fixture publishes"); return; }
        barrier->seal(); std::string error; barrier->poll(&error);
        check(!file->backend->cleanup().complete() && reached->load(), "native staging cleanup intent/result acknowledgement loss remains pending");
    }
    enabled->store(false);
    // Native counters distinguish cached result reconciliation from replay.
    // NotSubmitted can perform one new cleanup API, never replay Publish.
    const auto original_publishes = file->publishes.load(), original_deletes = file->deletes.load(), original_closes = file->closes.load(), original_probes = file->probes.load();
    check(f.finish() && file->publishes == (api == FileObjectApi::Publish && !result ? 0u : 1u) && file->deletes == 1 && file->closes == 1 &&
        (api != FileObjectApi::Probe || file->probes == 1) &&
        (!result || (api == FileObjectApi::Publish ? file->publishes == original_publishes : api == FileObjectApi::Delete ? file->deletes == original_deletes :
            api == FileObjectApi::Close ? file->closes == original_closes : file->probes == original_probes)),
        "the same original native results reconcile without repeating rename/delete/close/probe or borrowing a replacement's proof");
}
int unknown_publish_child(const std::filesystem::path& base) {
    Fixture f({}, base); auto barrier = f.barrier([] { return CleanupBarrierProof{true, true, {'U',77}}; }); auto root = f.directory(barrier);
    std::shared_ptr<File> file;
    file = f.file(root, barrier, FileObjectMode::Staging, [&](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api != FileObjectApi::Publish) return {};
        const auto r = rename_original(i, file->preparation.borrowed_parent->root.handle);
        if (static_cast<int32_t>(r.values[0]) < 0) throw std::runtime_error("isolated unknown publication failed before rename");
        throw std::runtime_error("actual original staging rename has no returned result");
    });
    if (!file->backend || !file->backend->ready() || publish(file)) return 10;
    barrier->seal(); std::string error; if (!barrier->poll(&error)) return 11;
    const auto state = file->backend->cleanup(); f.stop();
    if (state.effects_known || file->record->verified() || file->deletes || file->closes || root->deletes || root->closes) return 12;
    std::_Exit(0);
}
void unknown_producer_return() {
    const auto base = chast_test::scratch_directory("staging-unknown-publish"); if (base.empty()) { check(false, "unknown staging root creates"); return; }
    wchar_t exe[32768]{}; const auto length = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    if (!length || length >= std::size(exe)) { check(false, "current staging executable resolves"); return; }
    std::wstring command = L"\"" + std::wstring(exe) + L"\" --unknown-publish \"" + base.wstring() + L"\"";
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) { check(false, "isolated staging producer starts"); return; }
    const auto waited = WaitForSingleObject(child.hProcess, 12000); DWORD exit = 99;
    if (waited != WAIT_OBJECT_0) { TerminateProcess(child.hProcess, 98); WaitForSingleObject(child.hProcess, 3000); }
    GetExitCodeProcess(child.hProcess, &exit); CloseHandle(child.hThread); CloseHandle(child.hProcess);
    if (waited != WAIT_OBJECT_0 || exit) std::printf("     unknown staging wait=%lu exit=%lu\n", waited, exit);
    std::filesystem::path artifact;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(base / "resources")) if (entry.is_regular_file()) artifact = entry.path();
    std::ifstream original(artifact, std::ios::binary); const std::string actual{std::istreambuf_iterator<char>(original), std::istreambuf_iterator<char>()}; original.close();
    check(waited == WAIT_OBJECT_0 && !exit && artifact.filename() == L"payload.bin" && actual == "staged original", "the actual staged final file survives original producer death without a returned rename result");
    ControlCleanupContext expected; expected.store.host_id = "staging-lifetime-fixture"; expected.store.host_fingerprint = std::string(64, 'a'); std::string error;
    capture_control_cleanup_process(expected, &error); expected.runtime_id = std::string(32, '1'); expected.session_id = std::string(32, '2'); expected.connection_id = 1;
    expected.subject = "alice"; expected.revision.fill(8); expected.policy_serial = 17;
    std::shared_ptr<ControlCleanupJournal> reopened = ControlCleanupJournal::open((base / "journal").wstring(), expected.store, &error);
    check(reopened != nullptr, "the original protected staging journal reopens after process lock release");
    if (reopened) {
        const auto sessions = reopened->sessions(); bool unknown = false, drain = false, lineage = false;
        if (!sessions.empty()) for (const auto& r : sessions[0].resources) {
            if (r.prepared.size() < 4) continue;
            unknown |= std::equal(r.prepared.begin(), r.prepared.begin() + 4, "CFO3") && r.effect_pending && !r.effect_not_submitted && r.effect_result.empty();
            drain |= std::equal(r.prepared.begin(), r.prepared.begin() + 4, "CBP1") && r.disposition == ControlCleanupDisposition::Verified;
            lineage |= std::equal(r.prepared.begin(), r.prepared.begin() + 4, "CLP1") && r.disposition != ControlCleanupDisposition::Verified;
        }
        check(!sessions.empty() && sessions[0].context.process_id == child.dwProcessId && unknown && drain && lineage && !sessions[0].verified(),
            "a verified original drain barrier cannot substitute for unknown native publication or unresolved parent lineage");
        ControlCleanupCoordinator coordinator(reopened); const auto next = coordinator.prepare(expected, false);
        check(!next.error.ok() && !next.owner && std::filesystem::exists(artifact), "a new coordinator refuses old-process staging adoption and preserves the unknown final artifact");
    }
    reopened.reset(); std::error_code ignored; std::filesystem::remove_all(base, ignored);
}
}
int wmain(int argc, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 3 && std::wstring(argv[1]) == L"--unknown-publish") return unknown_publish_child(argv[2]);
    original_publication_call(); independent_generations(); foreign_barrier_and_codec(); mismatched_factory_barrier();
    failed_but_published(); pending_namespace_and_replacement(false); pending_namespace_and_replacement(true); unknown_producer_return();
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        barrier_faults(point); registration_fault(point, 1); registration_fault(point, 2); terminal_fault(point, 1); terminal_fault(point, 2);
        for (const auto api : {FileObjectApi::Publish, FileObjectApi::Delete, FileObjectApi::Close, FileObjectApi::Probe}) {
            native_confirmation_loss(point, api, false); native_confirmation_loss(point, api, true);
        }
    }
    return failures ? 1 : 0;
}
