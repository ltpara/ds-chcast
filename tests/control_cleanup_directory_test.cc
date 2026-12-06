#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#include "chast/control_cleanup_directory.h"
#include "chast/machine_state_security.h"
#include "chast/security.h"
#include "test_workdir.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>

namespace {
using namespace chast;
int failures = 0;
void check(bool value, const char* message) { std::printf("%s %s\n", value ? "PASS" : "FAIL", message); if (!value) ++failures; }
struct Fixture {
    std::filesystem::path base, parent, store;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    std::shared_ptr<ControlCleanupDirectoryJournal> record;
    std::shared_ptr<IObservedDirectory> original;
    std::vector<DirectoryIntent> calls;
    bool exact = true;
    Fixture(ControlCleanupJournalOptions options = {}, const std::filesystem::path& explicit_base = {}) {
        base = explicit_base.empty() ? chast_test::scratch_directory("control-directory-" + generate_control_cleanup_id()) : explicit_base; if (base.empty()) return;
        parent = base / "resources"; store = base / "journal";
        std::error_code ec; std::filesystem::create_directory(parent, ec); std::string error;
        context.store.host_id = "directory-fixture"; context.store.host_fingerprint = std::string(64, 'a');
        context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2'); context.connection_id = 1;
        context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17;
        if (ec || !capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(store.wstring(), &error)) return;
        journal = ControlCleanupJournal::open(store.wstring(), context.store, &error, std::move(options));
        if (!journal || !journal->begin(context, &error) ||
            !journal->prepare(context.session_id, 20, ControlCleanupResourceKind::ClipboardStaging, {'C', 'S', 'P', '1', 4}, &error) ||
            !journal->effect_intent(context.session_id, 20, 1, {'C', 'S', 'I', '1', 4}, &error)) { std::printf("     fixture: %s\n", error.c_str()); journal.reset(); return; }
        record = ControlCleanupDirectoryJournal::allocate(journal, context, 64, ControlCleanupResourceKind::ClipboardStaging, &error);
        if (!record) std::printf("     allocation: %s\n", error.c_str());
    }
    DirectoryObserver observer() {
        auto o = record->observer();
        o.retain_original = [this](auto backend) { if (!record->bind_original()) return false; original = backend; return true; }; return o;
    }
    DirectoryApiProvider api(DirectoryApiProvider override_api = {}) {
        return [this, override_api](const DirectoryIntent& i) -> std::optional<DirectoryResult> {
            std::vector<uint8_t> encoded; std::string error; bool found = false;
            if (encode_control_cleanup_directory_intent(i, encoded, &error)) for (const auto& s : journal->sessions())
                for (const auto& r : s.resources) if (r.id == record->resource_id() && r.effect_pending && r.effect_sequence == i.sequence && r.effect_intent == encoded) found = true;
            if (!found) exact = false; calls.push_back(i);
            return override_api ? override_api(i) : std::optional<DirectoryResult>{};
        };
    }
    bool cleanup() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5); std::string error;
        do {
            const auto s = original->cleanup();
            if (s.complete() && record->complete_retirement(s, &error)) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        } while (std::chrono::steady_clock::now() < deadline);
        std::printf("     directory cleanup: %s; journal: %s\n", original->status().error.c_str(), error.c_str()); return false;
    }
    unsigned count(DirectoryApi a) const { return static_cast<unsigned>(std::count_if(calls.begin(), calls.end(), [&](const auto& i) { return i.api == a; })); }
    ~Fixture() {
        original.reset(); record.reset(); journal.reset();
        if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); }
    }
};
void ordinary_root() {
    Fixture f; if (!f.record) { check(false, "directory fixture opens"); return; }
    std::string error; auto root = create_observed_directory(f.parent, f.observer(), &error, f.api());
    check(root && root->ready() && error.empty(), "relative native creation returns a ready original directory and identity"); if (!root) return;
    const auto path = root->path();
    check(std::filesystem::is_directory(path) && root->status().identity_known && !root->status().root_closed && f.exact,
        "actual root and parent anchors remain pinned after their durable preparation");
    check(!MoveFileExW(path.c_str(), (f.parent / "replacement").c_str(), 0), "an active original directory cannot be renamed beneath its owner");
    root.reset();
    check(std::filesystem::is_directory(path) && f.count(DirectoryApi::Delete) == 0, "caller destruction neither deletes the root nor manufactures cleanup proof");
    check(f.cleanup() && f.record->verified() && !std::filesystem::exists(path) && f.exact && f.count(DirectoryApi::Create) == 1 &&
        f.count(DirectoryApi::Delete) == 1 && f.count(DirectoryApi::CloseRoot) == 1,
        "one original delete, handle closure and actual namespace absence verify the directory");
    const auto sequence = f.journal->sequence();
    check(f.original->cleanup().complete() && f.record->complete_retirement(f.original->status(), &error) && f.journal->sequence() == sequence,
        "duplicate directory completion is idempotent and emits no extra API or journal transition");
}
void nonempty_root() {
    Fixture f; if (!f.record) { check(false, "nonempty directory fixture opens"); return; }
    std::string error; auto root = create_observed_directory(f.parent, f.observer(), &error, f.api());
    if (!root || !root->ready()) { check(false, "nonempty original directory creates"); return; }
    const auto child = std::filesystem::path(root->path()) / "keep.bin";
    { std::ofstream output(child); output << "actual child owner"; }
    const auto failed = root->cleanup();
    check(!failed.complete() && !failed.delete_accepted && std::filesystem::exists(child) && !f.record->verified(),
        "root owner refuses a nonempty tree and cannot substitute for child/file cleanup");
    std::filesystem::remove(child);
    check(f.cleanup() && f.record->verified() && f.count(DirectoryApi::Create) == 1 && f.exact,
        "after the actual child owner removes its file only the original directory is retried");
}
void identity_retry() {
    Fixture f; if (!f.record) { check(false, "identity retry fixture opens"); return; }
    std::atomic<bool> fail_query{true}; std::string error;
    auto root = create_observed_directory(f.parent, f.observer(), &error, f.api([&](const auto& i) -> std::optional<DirectoryResult> {
        if (i.api != DirectoryApi::QueryIdentity || !fail_query) return {};
        DirectoryResult r; r.api = i.api; r.sequence = i.sequence; r.handle = i.handle; r.executed = 3;
        r.errors[0] = r.errors[1] = ERROR_ACCESS_DENIED; return r;
    }));
    check(root && !root->ready() && root->status().created && !root->status().identity_known && !error.empty(),
        "identity query failure retains the actual atomically created handle instead of returning an empty owner");
    fail_query = false;
    check(f.cleanup() && f.record->verified() && f.count(DirectoryApi::Create) == 1 && f.count(DirectoryApi::Delete) == 1 && f.exact,
        "identity recovery queries the same original created handle and never reopens a path as its authority");
}
void result_failure(DirectoryApi api, ControlCleanupWritePoint point) {
    auto fault = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options;
    options.write_checkpoint = [fault, reached, point](auto at) {
        if (!fault->load()) return true;
        if (!reached->load() && at == point) { reached->store(true); return false; }
        return !(reached->load() && at == ControlCleanupWritePoint::Written);
    };
    Fixture f(options); if (!f.record) { check(false, "directory result fault fixture opens"); return; }
    auto observer = f.observer(); const auto complete = observer.complete; bool armed = false;
    observer.complete = [&, complete](const auto& r) {
        if (!armed && r.api == api) { armed = true; fault->store(true); }
        return complete(r);
    };
    std::string error; auto root = create_observed_directory(f.parent, std::move(observer), &error, f.api());
    if (!root) { check(false, "directory result fault retains its original owner"); return; }
    if (api != DirectoryApi::Create && api != DirectoryApi::QueryIdentity) root->cleanup();
    const auto uncertain = root->status();
    check(reached->load() && !uncertain.effects_known && !uncertain.complete() && !f.record->verified(),
        "written or published original directory result failure cannot manufacture closure or filesystem completion");
    root.reset(); fault->store(false);
    check(f.cleanup() && f.record->verified() && f.exact && f.count(DirectoryApi::Create) == 1 &&
        f.count(DirectoryApi::Delete) == 1 && f.count(DirectoryApi::CloseRoot) == 1 && f.count(DirectoryApi::Probe) == 1,
        "retained original API result reconciles after caller departure without creating, deleting or closing twice");
}
void preparation_failure(ControlCleanupWritePoint point) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options;
    options.write_checkpoint = [enabled, reached, point](auto at) {
        if (!enabled->load()) return true;
        if (!reached->load() && at == point) { reached->store(true); return false; }
        return !(reached->load() && at == ControlCleanupWritePoint::Written);
    };
    Fixture f(options); if (!f.record) { check(false, "directory preparation fault fixture opens"); return; }
    auto observer = f.observer(); const auto prepare = observer.prepare_owner;
    observer.prepare_owner = [&, prepare](const auto& p) { enabled->store(true); return prepare(p); };
    std::string error; auto root = create_observed_directory(f.parent, std::move(observer), &error, f.api());
    check(root && !root->ready() && reached->load() && f.count(DirectoryApi::Create) == 0 && !error.empty(),
        "unacknowledged directory preparation acquires no namespace effect");
    enabled->store(false);
    check(root && f.cleanup() && f.record->verified() && f.count(DirectoryApi::Create) == 0 && f.count(DirectoryApi::Delete) == 0,
        "unpublished or published preparation closes its original read anchors and retires without invented creation");
}
void gate_closure_after_intent() {
    Fixture f; if (!f.record) { check(false, "directory gate fixture opens"); return; }
    auto observer = f.observer(); const auto prepare = observer.prepare;
    observer.prepare = [&, prepare](const auto& i) {
        const bool saved = prepare(i); if (i.api == DirectoryApi::Create) f.original->close_admission(); return saved;
    };
    std::string error; auto root = create_observed_directory(f.parent, std::move(observer), &error, f.api());
    check(root && !root->ready() && f.count(DirectoryApi::Create) == 0 && !error.empty(),
        "ordinary gate closure after the saved create intent vetoes the actual namespace call");
    check(root && f.cleanup() && f.record->verified() && f.count(DirectoryApi::Create) == 0,
        "original not-submitted create intent retires without a phantom directory or lost sequence");
}
void intent_failure(DirectoryApi api, ControlCleanupWritePoint point) {
    auto fault = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options;
    options.write_checkpoint = [fault, reached, point](auto at) {
        if (!fault->load()) return true;
        if (!reached->load() && at == point) { reached->store(true); return false; }
        return !(reached->load() && at == ControlCleanupWritePoint::Written);
    };
    Fixture f(options); if (!f.record) { check(false, "directory intent fault fixture opens"); return; }
    auto observer = f.observer(); const auto prepare = observer.prepare; bool armed = false;
    observer.prepare = [&, prepare](const auto& i) {
        if (!armed && i.api == api) { armed = true; fault->store(true); } return prepare(i);
    };
    std::string error; auto root = create_observed_directory(f.parent, std::move(observer), &error, f.api());
    if (!root) { check(false, "directory intent fault retains its original owner"); return; }
    if (api != DirectoryApi::Create && api != DirectoryApi::QueryIdentity) root->cleanup();
    check(reached->load() && !root->status().complete() && !f.record->verified(),
        "unacknowledged directory intent never executes its corresponding namespace or handle call");
    fault->store(false);
    check(f.cleanup() && f.record->verified() && f.exact && f.count(DirectoryApi::Create) == (api == DirectoryApi::Create ? 0u : 1u) &&
        f.count(DirectoryApi::Delete) == (api == DirectoryApi::Create ? 0u : 1u),
        "original veto records NotSubmitted then cleans the actual resource without replaying an unused creation");
}
void result_acknowledgment_loss(bool after) {
    Fixture f; if (!f.record) { check(false, "directory acknowledgment fixture opens"); return; }
    auto observer = f.observer(); const auto complete = observer.complete; bool lost = false;
    observer.complete = [&, complete](const auto& r) {
        if (!lost && r.api == DirectoryApi::Delete) { lost = true; if (after) complete(r); throw std::runtime_error("original result acknowledgment lost"); }
        return complete(r);
    };
    std::string error; auto root = create_observed_directory(f.parent, std::move(observer), &error, f.api());
    if (!root || !root->ready()) { check(false, "directory acknowledgment original creates"); return; }
    check(!root->cleanup().complete() && lost && !f.record->verified(), "lost delete acknowledgment never invents directory completion");
    check(f.cleanup() && f.exact && f.count(DirectoryApi::Delete) == 1 && f.count(DirectoryApi::CloseRoot) == 1,
        "the exact original delete return survives both pre-save and post-save acknowledgment loss");
}
void pending_delete_and_replacement() {
    Fixture f; if (!f.record) { check(false, "pending deletion fixture opens"); return; }
    std::string error; auto root = create_observed_directory(f.parent, f.observer(), &error, f.api());
    if (!root || !root->ready()) { check(false, "pending deletion original creates"); return; }
    const auto path = root->path();
    HANDLE held = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    check(held != INVALID_HANDLE_VALUE, "an actual external reader shares deletion of the original directory");
    const auto pending = root->cleanup();
    check(!pending.complete() && pending.delete_accepted && pending.root_closed && !pending.namespace_resolved && !f.record->verified(),
        "delete acceptance and original handle closure cannot settle a directory still held by an external reader");
    if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
    check(CreateDirectoryW(path.c_str(), nullptr) != FALSE, "fixture installs another directory only after the original disappears");
    const auto keep = std::filesystem::path(path) / "new-owner.bin"; { std::ofstream file(keep); file << "replacement owner"; }
    check(f.cleanup() && f.count(DirectoryApi::Delete) == 1 && std::filesystem::exists(keep) && f.exact,
        "different replacement identity proves only the original disappearance and never receives a second delete");
}
bool junction(const std::filesystem::path& link, const std::filesystem::path& target) {
    if (!CreateDirectoryW(link.c_str(), nullptr)) return false;
    HANDLE h = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const auto print = target.wstring(), substitute = L"\\??\\" + print;
    const size_t sub_bytes = substitute.size() * sizeof(wchar_t), print_bytes = print.size() * sizeof(wchar_t);
    std::vector<uint8_t> b(16 + sub_bytes + print_bytes + 2 * sizeof(wchar_t));
    *reinterpret_cast<ULONG*>(b.data()) = IO_REPARSE_TAG_MOUNT_POINT; *reinterpret_cast<USHORT*>(b.data() + 4) = static_cast<USHORT>(b.size() - 8);
    *reinterpret_cast<USHORT*>(b.data() + 10) = static_cast<USHORT>(sub_bytes); *reinterpret_cast<USHORT*>(b.data() + 12) = static_cast<USHORT>(sub_bytes + sizeof(wchar_t));
    *reinterpret_cast<USHORT*>(b.data() + 14) = static_cast<USHORT>(print_bytes);
    std::memcpy(b.data() + 16, substitute.c_str(), sub_bytes + sizeof(wchar_t));
    std::memcpy(b.data() + 16 + sub_bytes + sizeof(wchar_t), print.c_str(), print_bytes + sizeof(wchar_t));
    DWORD returned = 0; const bool ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, b.data(), static_cast<DWORD>(b.size()), nullptr, 0, &returned, nullptr) != FALSE;
    CloseHandle(h); return ok;
}
void reparse_parent_and_collision() {
    for (const bool collision : {false, true}) {
        Fixture f; if (!f.record) { check(false, "directory path boundary fixture opens"); return; }
        std::string error;
        const auto existing = collision ? f.parent / ("chast-directory-" + f.record->object_id()) : f.parent / "alias";
        const auto target = f.base / "outside"; std::filesystem::create_directory(target);
        const auto keep = (collision ? existing : target) / "keep.bin";
        if (collision) std::filesystem::create_directory(existing);
        else { if (!junction(existing, target)) { check(false, "isolated junction fixture creates"); return; } }
        { std::ofstream file(keep); file << "other owner"; }
        auto root = create_observed_directory(collision ? f.parent : existing, f.observer(), &error, f.api());
        check(root && !root->ready() && !error.empty() && std::filesystem::exists(keep),
            "parent reparse and final-name collision refuse ordinary directory creation and preserve foreign data");
        check(root && f.cleanup() && f.record->verified() && f.count(DirectoryApi::Delete) == 0 && std::filesystem::exists(keep),
            "a refused directory owner retires only its actual read anchors and never adopts an existing path");
        if (!collision) check(RemoveDirectoryW(existing.c_str()) != FALSE, "remove only the isolated junction after its owner releases all anchors");
    }
}
void cleanup_reserve() {
    ControlCleanupJournalOptions options; options.max_records = 160;
    Fixture f(options); if (!f.record) { check(false, "directory cleanup reserve fixture opens"); return; }
    std::string error; auto root = create_observed_directory(f.parent, f.observer(), &error, f.api());
    if (!root || !root->ready()) { check(false, "directory creates before ordinary capacity is exhausted"); return; }
    uint64_t next = 100;
    while (f.journal->prepare(f.context.session_id, next, ControlCleanupResourceKind::FileSource, {1}, &error)) ++next;
    check(next > 100 && !error.empty() && f.cleanup() && f.record->verified() && f.exact,
        "ordinary journal exhaustion preserves independent original directory delete and close capacity");
}
void probe_close_failure(ControlCleanupWritePoint point, bool intent_fault) {
    auto fault = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options;
    options.write_checkpoint = [fault, reached, point](auto at) {
        if (!fault->load()) return true;
        if (!reached->load() && at == point) { reached->store(true); return false; }
        return !(reached->load() && at == ControlCleanupWritePoint::Written);
    };
    Fixture f(options); if (!f.record) { check(false, "probe close fixture opens"); return; }
    auto observer = f.observer(); const auto prepare = observer.prepare; const auto complete = observer.complete;
    bool armed = false;
    observer.prepare = [&, prepare](const auto& i) {
        if (intent_fault && !armed && i.api == DirectoryApi::CloseProbe) { armed = true; fault->store(true); }
        return prepare(i);
    };
    observer.complete = [&, complete](const auto& r) {
        if (!intent_fault && !armed && r.api == DirectoryApi::CloseProbe) { armed = true; fault->store(true); }
        return complete(r);
    };
    std::filesystem::path replacement, keep; bool probed = false, close_failed = false; std::string error;
    auto root = create_observed_directory(f.parent, std::move(observer), &error, f.api([&](const auto& i) -> std::optional<DirectoryResult> {
        if (i.api == DirectoryApi::Probe && !probed) {
            probed = true; replacement = f.original->path();
            if (!CreateDirectoryW(replacement.c_str(), nullptr)) throw std::runtime_error("cannot create isolated replacement");
            keep = replacement / "keep.bin"; { std::ofstream file(keep); file << "foreign replacement"; }
            HANDLE h = CreateFileW(replacement.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot open isolated probe handle");
            DirectoryResult r; r.sequence = i.sequence; r.api = i.api; r.handle = reinterpret_cast<uintptr_t>(h); r.executed = 15;
            r.values[0] = 1; FILE_ID_INFO id{}; BY_HANDLE_FILE_INFORMATION info{};
            r.values[1] = GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof(id)); r.errors[1] = r.values[1] ? 0 : GetLastError();
            r.values[2] = GetFileInformationByHandle(h, &info); r.errors[2] = r.values[2] ? 0 : GetLastError();
            if (r.values[1]) { r.identity.volume = id.VolumeSerialNumber; std::copy(std::begin(id.FileId.Identifier), std::end(id.FileId.Identifier), r.identity.file_id.begin()); }
            if (r.values[2]) { r.identity.created = (static_cast<uint64_t>(info.ftCreationTime.dwHighDateTime) << 32) | info.ftCreationTime.dwLowDateTime;
                r.identity.attributes = info.dwFileAttributes; r.identity.links = info.nNumberOfLinks; }
            // Simulate a failed original Close on a real test-owned handle.
            r.errors[3] = ERROR_ACCESS_DENIED; return r;
        }
        if (i.api == DirectoryApi::CloseProbe && !close_failed) {
            close_failed = true; DirectoryResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.executed = 1;
            r.errors[0] = ERROR_ACCESS_DENIED; return r;
        }
        return {};
    }));
    if (!root || !root->ready()) { check(false, "original root creates before probe close fault"); return; }
    const auto first = root->cleanup();
    check(probed && first.namespace_resolved && !first.probe_closed && !first.complete() && !f.record->verified(),
        "replacement identity cannot hide a failed original probe-handle close");
    const auto second = root->cleanup();
    check(reached->load() && !second.complete() && !f.record->verified(), "probe close intent or result failure keeps the exact original handle pending");
    fault->store(false);
    check(f.cleanup() && f.record->verified() && f.exact && std::filesystem::exists(keep) && f.count(DirectoryApi::Delete) == 1 &&
        f.count(DirectoryApi::Probe) == 1 && f.count(DirectoryApi::CloseProbe) == 2,
        "failed probe close retries the original handle, reconciles its exact return and preserves the replacement");
}
void in_flight_cleanup() {
    Fixture f; if (!f.record) { check(false, "in-flight directory fixture opens"); return; }
    std::atomic<bool> entered{false}, release{false}; std::string error;
    auto root = create_observed_directory(f.parent, f.observer(), &error, f.api([&](const auto& i) -> std::optional<DirectoryResult> {
        if (i.api == DirectoryApi::Delete) {
            entered = true; while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return {};
    }));
    if (!root || !root->ready()) { check(false, "original directory creates before in-flight cleanup"); return; }
    std::thread worker([root] { root->cleanup(); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!entered && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const auto started = std::chrono::steady_clock::now(); root->close_admission();
    const auto s = root->status(), retry = root->cleanup();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    check(entered && elapsed < std::chrono::milliseconds(250) && s.calling && retry.calling && s.ordinary_closed && !s.complete() &&
        !f.record->verified(), "in-flight filesystem calls leave status and admission closure nonblocking without forged completion");
    release = true; worker.join();
    check(f.cleanup() && f.exact && f.count(DirectoryApi::Delete) == 1 && f.count(DirectoryApi::Create) == 1,
        "after the original in-flight return only that owner's remaining cleanup is completed");
}
void failed_creation_with_foreign_path() {
    Fixture f; if (!f.record) { check(false, "failed creation fixture opens"); return; }
    const auto foreign = f.parent / ("chast-directory-" + f.record->object_id());
    const auto keep = foreign / "keep.bin"; std::string error;
    auto root = create_observed_directory(f.parent, f.observer(), &error, f.api([&](const auto& i) -> std::optional<DirectoryResult> {
        if (i.api != DirectoryApi::Create) return {};
        if (!CreateDirectoryW(foreign.c_str(), nullptr)) throw std::runtime_error("cannot create isolated foreign path");
        { std::ofstream file(keep); file << "unowned existing file"; }
        DirectoryResult r; r.sequence = i.sequence; r.api = i.api; r.executed = 1;
        r.values[0] = r.io_status = 0xc0000022u; r.errors[0] = ERROR_ACCESS_DENIED; return r;
    }));
    const auto s = root ? root->cleanup() : DirectoryCleanupStatus{};
    check(root && !root->ready() && !s.creation_known && !s.created && !s.complete() && !f.record->verified() &&
        std::filesystem::exists(keep) && f.count(DirectoryApi::Delete) == 0,
        "a failed create with an unowned existing path cannot adopt its identity or delete its files");
    // The fixture is the actual foreign owner; the observed owner cannot do this.
    std::filesystem::remove(keep); std::filesystem::remove(foreign);
    check(root && f.cleanup() && f.record->verified() && f.count(DirectoryApi::Create) == 1 && f.count(DirectoryApi::Delete) == 0 && f.exact,
        "only independent disappearance of the foreign path settles failed-creation uncertainty");
}
void retention_before_initialization() {
    for (unsigned mode = 0; mode != 3; ++mode) {
        Fixture f; if (!f.record) { check(false, "directory retention fixture opens"); return; }
        auto observer = f.observer(); const auto retain = observer.retain_original;
        observer.retain_original = [&, retain](auto backend) {
            if (!retain(backend)) return false;
            if (mode == 0) return false;
            if (mode == 1) throw std::runtime_error("original retention acknowledgment lost");
            backend->close_admission(); std::string failure; return f.record->begin_retirement(&failure);
        };
        std::string error; auto root = create_observed_directory(f.parent, std::move(observer), &error, f.api());
        check(root && !root->ready() && !error.empty() && f.calls.empty(),
            "retention acknowledgment loss or retirement before initialization executes no directory API");
        check(root && f.cleanup() && f.record->verified() && f.calls.empty(),
            "the retained unused original directory retires without invented preparation or handle identity");
    }
}
int unknown_child(const std::filesystem::path& base) {
    Fixture f({}, base); if (!f.record) return 10;
    std::string error; auto root = create_observed_directory(f.parent, f.observer(), &error, f.api([](const auto& i) -> std::optional<DirectoryResult> {
        if (i.api == DirectoryApi::Delete) {
            FILE_DISPOSITION_INFO disposition{TRUE};
            if (!SetFileInformationByHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(i.handle)), FileDispositionInfo, &disposition, sizeof(disposition)))
                throw std::runtime_error("delete failed before returning");
            throw std::runtime_error("the invoked original API did not return its result");
        }
        return {};
    }));
    if (!root || !root->ready()) return 11;
    const auto s = root->cleanup(); root->cleanup();
    const auto sessions = f.journal->sessions();
    const auto r = std::find_if(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& r) { return r.id == 64; });
    if (s.effects_known || f.record->verified() || r == sessions[0].resources.end() || !r->effect_pending || r->effect_not_submitted || !r->effect_result.empty()) return 12;
    std::_Exit(0); // only this isolated child: emulate producer death, skip all destructors
}
void missing_original_return() {
    const auto base = chast_test::scratch_directory("directory-unknown-child");
    if (base.empty()) { check(false, "missing-return child root creates"); return; }
    wchar_t exe[32768]{}; const auto size = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    if (!size || size >= std::size(exe)) { check(false, "current directory test path resolves"); return; }
    std::wstring command = L"\"" + std::wstring(exe) + L"\" --unknown-return \"" + base.wstring() + L"\"";
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) {
        check(false, "isolated missing-return producer starts"); return;
    }
    const auto waited = WaitForSingleObject(child.hProcess, 12000); DWORD exit = 99;
    if (waited != WAIT_OBJECT_0) { TerminateProcess(child.hProcess, 98); WaitForSingleObject(child.hProcess, 3000); }
    GetExitCodeProcess(child.hProcess, &exit); CloseHandle(child.hThread); CloseHandle(child.hProcess);
    check(waited == WAIT_OBJECT_0 && exit == 0, "invoked API with no original return stays unknown through isolated producer death");
    ControlCleanupContext expected; std::string error;
    expected.store.host_id = "directory-fixture"; expected.store.host_fingerprint = std::string(64, 'a');
    if (!capture_control_cleanup_process(expected, &error)) { check(false, "missing-return reader identity captures"); return; }
    auto reopened = ControlCleanupJournal::open((base / "journal").wstring(), expected.store, &error);
    check(reopened != nullptr, "protected original directory journal reopens after the actual process lock releases");
    if (reopened) {
        const auto sessions = reopened->sessions();
        const auto r = std::find_if(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& r) { return r.id == 64; });
        check(sessions[0].context.process_id == child.dwProcessId && sessions[0].context.process_id != GetCurrentProcessId() &&
            r != sessions[0].resources.end() && r->effect_pending && !r->effect_not_submitted && r->effect_result.empty() &&
            r->disposition == ControlCleanupDisposition::Retiring && !sessions[0].verified(),
            "a new reader preserves the original process and unknown delete, even when OS exit made the path disappear");
        reopened.reset();
    }
    std::error_code ignored; std::filesystem::remove_all(base, ignored);
}
}
int wmain(int argc, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 3 && std::wstring(argv[1]) == L"--unknown-return") return unknown_child(argv[2]);
    ordinary_root(); nonempty_root(); identity_retry(); gate_closure_after_intent();
    result_acknowledgment_loss(false); result_acknowledgment_loss(true); pending_delete_and_replacement(); reparse_parent_and_collision(); cleanup_reserve();
    missing_original_return(); in_flight_cleanup(); failed_creation_with_foreign_path(); retention_before_initialization();
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        probe_close_failure(point, false); probe_close_failure(point, true);
        preparation_failure(point);
        for (const auto api : {DirectoryApi::Create, DirectoryApi::QueryIdentity, DirectoryApi::Delete, DirectoryApi::CloseRoot,
            DirectoryApi::Probe, DirectoryApi::CloseAnchor}) { result_failure(api, point); intent_failure(api, point); }
    }
    return failures ? 1 : 0;
}
