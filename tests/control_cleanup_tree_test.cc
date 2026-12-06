#define NOMINMAX
#include <windows.h>
#include <openssl/sha.h>
#include "chast/control_cleanup_admission.h"
#include "chast/control_cleanup_directory_borrow.h"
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
bool wait(const std::function<bool()>& read) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    while (!read() && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(10)); return read();
}
std::span<const uint8_t> bytes(const char* s) { return {reinterpret_cast<const uint8_t*>(s), std::char_traits<char>::length(s)}; }
struct Directory {
    std::shared_ptr<ControlCleanupDirectoryJournal> record;
    std::shared_ptr<IObservedDirectory> backend;
    DirectoryPreparation preparation;
    std::atomic<unsigned> deletes{0}, closes{0}, creates{0};
    std::atomic<uint64_t> handle{0};
};
struct File {
    std::shared_ptr<ControlCleanupFileJournal> record;
    std::shared_ptr<IObservedFileObject> backend;
    FileObjectPreparation preparation;
    std::atomic<unsigned> opens{0}, deletes{0}, closes{0}, anchors{0};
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
    Kind kind;
    Fixture(ControlCleanupJournalOptions options = {}, Kind scope = Kind::FileReceive) : kind(scope) {
        base = chast_test::scratch_directory("tree-borrow-" + generate_control_cleanup_id()); if (base.empty()) return;
        resources = base / "resources"; store = base / "journal"; std::filesystem::create_directory(resources);
        context.store.host_id = "tree-fixture"; context.store.host_fingerprint = std::string(64, 'a'); context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2');
        context.connection_id = 1; context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17; std::string error;
        if (!capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(store.wstring(), &error)) return;
        journal = ControlCleanupJournal::open(store.wstring(), context.store, &error, std::move(options)); if (!journal) return;
        coordinator = std::make_unique<ControlCleanupCoordinator>(journal); auto prepared = coordinator->prepare(context, false);
        admission = std::dynamic_pointer_cast<ControlCleanupAdmission>(prepared.owner);
        if (!admission || !admission->begin_application().ok()) { admission.reset(); return; }
        for (unsigned n = 2; n <= 13; ++n) { const auto k = static_cast<Kind>(n); if (k == Kind::Transport) continue;
            admission->attach_resource_proof(k, [ready = aggregate, scope, k] { return ControlCleanupProof{true, k != scope || ready->load(), {static_cast<uint8_t>(k), 7}}; }); }
    }
    std::shared_ptr<Directory> directory(const std::shared_ptr<Directory>& parent = {}, DirectoryApiProvider override = {}, const std::wstring& name = {},
        const std::function<void(DirectoryObserver&)>& adjust = {}, const std::shared_ptr<ControlCleanupBarrierJournal>& barrier = {}) {
        auto value = std::make_shared<Directory>(); directories.push_back(value); if (!admission) return value; DirectoryObserver o; std::string error;
        if (!admission->prepare_directory(kind, o, value->record, &error, parent ? parent->record : nullptr, barrier, name)) { std::printf("     directory prepare: %s\n", error.c_str()); return value; }
        const auto prepare = o.prepare_owner; const auto complete = o.complete;
        o.prepare_owner = [value, prepare](const auto& p) { value->preparation = p; return prepare(p); };
        o.complete = [value, complete](const auto& r) { if (r.api == DirectoryApi::Create && r.handle) value->handle = r.handle; return complete(r); };
        if (adjust) adjust(o);
        auto api = [value, override](const auto& i) -> std::optional<DirectoryResult> {
            if (i.api == DirectoryApi::Create) ++value->creates; if (i.api == DirectoryApi::Delete) ++value->deletes; if (i.api == DirectoryApi::CloseRoot) ++value->closes;
            return override ? override(i) : std::optional<DirectoryResult>{};
        };
        value->backend = parent ? create_observed_child_directory(std::move(o), &error, api) : create_observed_directory(resources, std::move(o), &error, api);
        if (!value->backend || !value->backend->ready()) std::printf("     directory create: %s\n", error.c_str());
        admission->accept_directory(value->record, value->backend, &error); return value;
    }
    std::shared_ptr<File> file(const std::shared_ptr<Directory>& parent, FileObjectApiProvider override = {}, bool borrowed = true,
        const std::function<void(FileObjectObserver&)>& adjust = {}) {
        auto value = std::make_shared<File>(); files.push_back(value); if (!admission) return value; FileObjectObserver o; std::string error;
        const auto mode = kind == Kind::FileSource ? FileObjectMode::Source : FileObjectMode::Temporary;
        if (!admission->prepare_file_object(kind, mode, o, value->record, &error, borrowed ? parent->record : nullptr)) { std::printf("     file prepare: %s\n", error.c_str()); return value; }
        const auto prepare = o.prepare_owner; o.prepare_owner = [value, prepare](const auto& p) { value->preparation = p; return prepare(p); }; if (adjust) adjust(o);
        auto api = [value, override](const auto& i) -> std::optional<FileObjectResult> {
            if (i.api == FileObjectApi::Open) ++value->opens; if (i.api == FileObjectApi::Delete) ++value->deletes; if (i.api == FileObjectApi::Close) ++value->closes; if (i.api == FileObjectApi::CloseAnchor) ++value->anchors;
            return override ? override(i) : std::optional<FileObjectResult>{};
        };
        const auto leaf = mode == FileObjectMode::Source ? L"source.bin" : L"";
        value->backend = borrowed ? create_observed_child_file_object(mode, leaf, std::move(o), &error, api) :
            create_observed_file_object(parent->backend->path(), mode, leaf, std::move(o), &error, api);
        if (!value->backend || !value->backend->ready()) std::printf("     file create: %s\n", error.c_str());
        admission->accept_file_object(value->record, value->backend, &error); return value;
    }
    void stop() {
        if (!admission) return; InputCleanupStatus input; input.thread_joined = true;
        QuicTransportCleanupStatus transport; transport.started = transport.permissions_closed = transport.connection_closed = transport.callbacks_drained = transport.streams_closed = true;
        admission->observe_cleanup(input, transport);
    }
    bool finish() { aggregate->store(true); stop(); return coordinator && wait([&] { return coordinator->retained() == 0; }); }
    ~Fixture() { finish(); admission.reset(); coordinator.reset(); files.clear(); directories.clear(); journal.reset(); if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); } }
};
void named_tree() {
    Fixture f; auto root = f.directory(); auto sub = f.directory(root, {}, L"Documents"); auto nested = f.directory(sub, {}, L"\u8d44\u6599 \U0001f4c1");
    if (!nested->backend || !nested->backend->ready()) { check(false, "named original tree creates"); return; }
    auto file = f.file(nested); std::string error; size_t count = 0;
    const auto path = std::filesystem::path(root->backend->path()) / L"Documents" / L"\u8d44\u6599 \U0001f4c1";
    check(sub->preparation.named_child && nested->preparation.named_child && nested->backend->path() == path.wstring() &&
        nested->preparation.borrowed_parent && nested->preparation.borrowed_parent->root.handle == sub->handle &&
        file->backend && file->backend->write(bytes("named tree"), count, &error) && count == 10,
        "named Unicode/surrogate-pair directories preserve the exact tree names and borrow only their original parent handles");
    auto collision = f.directory(root, {}, L"documents");
    check(collision->backend && !collision->backend->ready() && collision->creates == 1 && collision->preparation.anchors.empty() &&
        std::filesystem::exists(path) && sub->backend->ready(),
        "case-insensitive name collision preserves the existing original child without opening or adopting it");
    check(f.finish() && sub->record->verified() && nested->record->verified() && file->record->verified() && collision->record->verified() &&
        collision->deletes == 0 && collision->closes == 0 && sub->deletes == 1 && nested->deletes == 1 && !std::filesystem::exists(path),
        "named descendants settle native proofs and independent leases before their parents, and a collision performs no deletion");
    const auto sessions = f.journal->sessions(); unsigned named = 0; bool proofs = true;
    for (const auto& r : sessions[0].resources) if (r.prepared.size() > 4 && std::equal(r.prepared.begin(), r.prepared.begin() + 4, "CDA4")) {
        std::array<uint8_t, 32> hash{}; SHA256(r.prepared.data(), r.prepared.size(), hash.data());
        ++named; proofs &= r.disposition == ControlCleanupDisposition::Verified && r.retirement_evidence.size() > 4 &&
            std::equal(r.retirement_evidence.begin(), r.retirement_evidence.begin() + 4, "CDE4") && r.retirement_evidence.size() >= hash.size() &&
            std::equal(hash.begin(), hash.end(), r.retirement_evidence.end() - hash.size());
    }
    check(named == 3 && proofs, "CDA4/CDE4 bind the exact requested component, original parent and immutable preparation digest");
}
void named_boundaries() {
    Fixture f; auto root = f.directory(); if (!root->backend || !root->backend->ready()) { check(false, "named boundary root creates"); return; }
    const auto before = f.journal->sequence(); bool rejected = true; std::string error;
    std::vector<std::wstring> invalid{L".", L"..", L"a/b", L"a\\b", L"C:child", L"child:", L"CON.txt", L"LPT1", L"tail.", L"tail ", std::wstring(256, L'x'), std::wstring(1, 0xd800), std::wstring(1, 0xdc00), std::wstring(1, L'\0')};
    for (const auto& name : invalid) { DirectoryObserver o; std::shared_ptr<ControlCleanupDirectoryJournal> record;
        rejected &= !f.admission->prepare_directory(f.kind, o, record, &error, root->record, {}, name) && !record;
    }
    DirectoryObserver root_observer; std::shared_ptr<ControlCleanupDirectoryJournal> root_record;
    rejected &= !f.admission->prepare_directory(f.kind, root_observer, root_record, &error, {}, {}, L"named-root") && !root_record;
    check(rejected && f.journal->sequence() == before && root->backend->ready(),
        "unsafe components and named roots are refused before allocation, parent borrow or native effects");
    auto substituted = f.directory(root, {}, L"original-name", [](auto& o) { o.child_name = L"substituted-name"; });
    check(substituted->backend && !substituted->backend->ready() && substituted->creates == 0 && !root->backend->status().children_closed,
        "factory observer cannot substitute a different safe name for the retained original directory plan");
    auto changed = root->preparation; changed.named_child = true; changed.leaf = L"named-root"; std::vector<uint8_t> encoded;
    check(!encode_control_cleanup_directory_preparation(changed, f.kind, encoded, &error), "the durable codec independently refuses a named root with reopened anchors");
    check(f.finish() && substituted->record->verified() && root->record->verified() && substituted->creates == 0 && substituted->deletes == 0,
        "a rejected name substitution retires only its unused original plan and returns the exact original parent borrow");
}
void named_staging_barrier() {
    Fixture f({}, Kind::ClipboardStaging); auto drained = std::make_shared<std::atomic<bool>>(false); std::string error;
    std::shared_ptr<ControlCleanupBarrierJournal> barrier;
    if (!f.admission || !f.admission->prepare_cleanup_barrier(f.kind, 19, [drained] { return CleanupBarrierProof{true, drained->load(), {'N','T','D','1',19}}; }, barrier, &error)) {
        check(false, "named staging lifetime prepares"); return;
    }
    auto root = f.directory({}, {}, {}, {}, barrier); auto sub = f.directory(root, {}, L"EmptyFolder", {}, barrier); auto nested = f.directory(sub, {}, L"Nested", {}, barrier);
    if (!nested->backend || !nested->backend->ready()) { drained->store(true); check(false, "named staging directories create"); return; }
    const auto path = nested->backend->path(); f.stop();
    check(!barrier->verified() && !nested->backend->cleanup().complete() && nested->deletes == 0 && sub->deletes == 0 && root->deletes == 0 && std::filesystem::exists(path),
        "even empty named staging directories wait for the original generation's durable lifetime proof");
    drained->store(true); check(f.finish() && barrier->verified() && nested->record->verified() && sub->record->verified() && root->record->verified() &&
        nested->deletes == 1 && sub->deletes == 1 && root->deletes == 1 && !std::filesystem::exists(path),
        "CDA4 named parents and children independently settle their barrier and actual lease returns before deletion");
}
void named_write_fault(ControlCleanupWritePoint point, unsigned phase) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) {
        if (enabled->load() && at == point) { reached->store(true); return false; } return true;
    };
    Fixture f(options); auto root = f.directory();
    auto armed = std::make_shared<std::atomic<bool>>(true);
    auto child = f.directory(root, {}, L"original-named-child", [enabled, armed, phase](auto& o) {
        if (phase == 0) { const auto prepare = o.prepare_owner; o.prepare_owner = [enabled, prepare](const auto& p) { enabled->store(true); return prepare(p); }; }
        if (phase == 1) { const auto prepare = o.prepare; o.prepare = [enabled, prepare](const auto& i) { if (i.api == DirectoryApi::Create) enabled->store(true); return prepare(i); }; }
        if (phase == 2) { const auto complete = o.complete; o.complete = [enabled, armed, complete](const auto& r) { if (r.api == DirectoryApi::Create && armed->exchange(false)) enabled->store(true); return complete(r); }; }
    });
    check(child->backend && !child->backend->ready() && reached->load() && child->creates == (phase == 2 ? 1u : 0u) &&
        !root->backend->status().children_closed && root->deletes == 0,
        "unacknowledged named preparation/create intent/create result retains the original child and blocks parent deletion");
    enabled->store(false); check(f.finish() && child->record->verified() && root->record->verified() && child->creates == (phase == 2 ? 1u : 0u) &&
        child->deletes == (phase == 2 ? 1u : 0u) && root->deletes == 1,
        "named child acknowledgement recovery confirms the same original name/result without replaying creation");
}
void nested_tree() {
    Fixture f; auto root = f.directory(); if (!root->backend || !root->backend->ready()) { check(false, "original root creates"); return; }
    auto path_reopen = f.file(root, {}, false);
    check(path_reopen->backend && !path_reopen->backend->ready() && path_reopen->opens == 0, "path reopening of a DELETE-owning pinned root is rejected without opening a child file");
    auto sub = f.directory(root); auto file = f.file(sub);
    if (!sub->backend || !sub->backend->ready() || !file->backend || !file->backend->ready()) { check(false, "borrowed nested tree creates"); return; }
    check(sub->preparation.anchors.empty() && sub->preparation.borrowed_parent && sub->preparation.borrowed_parent->root.handle == root->handle &&
        file->preparation.anchors.empty() && file->preparation.borrowed_parent && file->preparation.borrowed_parent->root.handle == sub->handle,
        "nested directory/file open relative to the actual original parent handles, owning no reopened ancestor handles");
    size_t count = 0; std::string error; check(file->backend->write(bytes("nested original"), count, &error) && count == 15, "borrowed temporary child performs its actual write");
    const auto root_path = root->backend->path(); const auto blocked = root->backend->cleanup();
    check(!blocked.children_closed && !blocked.complete() && root->deletes == 0 && root->closes == 0, "root cleanup waits for its durable child lineage before any Delete or CloseRoot");
    f.stop(); check(wait([&] { return root->record->verified() && sub->record->verified() && file->record->verified(); }) &&
        root->deletes == 1 && sub->deletes == 1 && file->deletes == 1 && file->closes == 1 && file->anchors == 0 && !std::filesystem::exists(root_path) && f.coordinator->retained() == 1,
        "children return after native proofs, parents delete once in order, and the original aggregate barrier still holds the admission");
    check(f.finish() && f.journal->sessions()[0].verified(), "the nested original tree completes only with the original aggregate proof");
    const auto sessions = f.journal->sessions(); const auto scope = std::find_if(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& r) { return r.id == 16 + static_cast<uint8_t>(Kind::FileReceive); });
    unsigned leases = 0; bool exact = true;
    for (const auto& r : sessions[0].resources) if (r.prepared.size() >= 4 && std::equal(r.prepared.begin(), r.prepared.begin() + 4, "CLP1")) {
        ++leases; exact &= r.disposition == ControlCleanupDisposition::Verified && r.retirement_evidence.size() == 101 && std::equal(r.retirement_evidence.begin(), r.retirement_evidence.begin() + 4, "CLT1"); }
    check(leases == 2 && exact && scope != sessions[0].resources.end() && scope->retirement_evidence.size() > 4 &&
        std::equal(scope->retirement_evidence.begin(), scope->retirement_evidence.begin() + 4, "CTT1"), "CTT1 explicitly binds the original directories, files, durable child leases and aggregate evidence");
}
void independent_child_runner() {
    Fixture f; auto root = f.directory(); auto other = f.directory(); std::atomic<bool> entered{false}, release{false};
    auto file = f.file(root, [&](const auto& i) -> std::optional<FileObjectResult> { if (i.api == FileObjectApi::Delete) { entered = true; while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1)); } return {}; });
    auto second = f.file(other); if (!file->backend || !file->backend->ready() || !second->backend || !second->backend->ready()) { release = true; check(false, "independent borrowed children create"); return; }
    f.stop(); const bool progressed = wait([&] { return entered.load() && second->record->verified() && other->record->verified(); });
    check(progressed && !file->record->verified() && !root->record->verified() && root->deletes == 0 && root->closes == 0,
        "a held child filesystem call blocks only its original parent while the independent tree finishes");
    const auto start = std::chrono::steady_clock::now(); root->backend->close_admission(); const auto state = root->backend->status();
    check(!state.children_closed && !state.complete() && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(250), "parent status and gate closure do not wait for an in-flight child API");
    release = true; check(f.finish() && file->record->verified() && root->record->verified() && root->deletes == 1 && file->deletes == 1, "after the original child return only remaining parent cleanup runs");
}
void parent_busy_observation() {
    Fixture f; std::atomic<bool> entered{false}, release{false};
    auto root = f.directory({}, [&](const auto& i) -> std::optional<DirectoryResult> {
        if (i.api == DirectoryApi::Delete) { entered = true; while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1)); } return {};
    });
    f.stop(); const bool busy = wait([&] { return entered.load(); });
    const auto state = root->backend->status();
    check(busy && state.calling && !state.children_closed && !state.complete(),
        "a busy parent query cannot report child closure that it has not observed");
    release = true; check(f.finish(), "the busy parent retains and finishes its exact original delete after return");
}
void lease_preparation_failure(ControlCleanupWritePoint point) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) { if (enabled->load() && at == point) { reached->store(true); return false; } return true; };
    Fixture f(options); auto root = f.directory(); enabled->store(true); auto file = f.file(root);
    check(file->backend && !file->backend->ready() && reached->load() && file->opens == 0 && !root->backend->status().children_closed,
        "unacknowledged child lease never exposes the parent handle for child namespace effects");
    enabled->store(false); check(f.finish() && file->record->verified() && root->record->verified() && file->opens == 0 && file->deletes == 0 && root->deletes == 1,
        "Written/Published child lease failure reconciles only the unused original child and then returns the actual parent borrow");
}
void lease_terminal_failure(ControlCleanupWritePoint point, unsigned fail_at) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false); auto checkpoints = std::make_shared<std::atomic<unsigned>>(0);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, checkpoints, point, fail_at](auto at) {
        if (!enabled->load()) return true;
        if (at == point && checkpoints->fetch_add(1) + 1 == fail_at) { reached->store(true); return false; }
        return !(reached->load() && at == ControlCleanupWritePoint::Written);
    };
    Fixture f(options); auto root = f.directory(); auto file = f.file(root); if (!file->backend || !file->backend->ready()) { check(false, "child creates before lease terminal failure"); return; }
    const auto native = file->backend->cleanup(); std::string error; enabled->store(true);
    check(native.complete() && !file->record->complete_retirement(native, &error) && reached->load() && file->record->native_verified() && !file->record->verified() &&
        !root->backend->status().children_closed && root->deletes == 0 && root->closes == 0, "native child completion cannot replace an unacknowledged durable borrow return");
    enabled->store(false); check(file->record->complete_retirement(native, &error) && f.finish() && file->deletes == 1 && file->closes == 1 && root->deletes == 1,
        "the original child and borrow terminal proofs reconcile without repeating child Delete/Close");
}
void child_preparation_failure(ControlCleanupWritePoint point) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) { if (enabled->load() && at == point) { reached->store(true); return false; } return true; };
    Fixture f(options); auto root = f.directory(); auto file = f.file(root, {}, true, [enabled](auto& o) {
        const auto prepare = o.prepare_owner; o.prepare_owner = [enabled, prepare](const auto& p) { enabled->store(true); return prepare(p); };
    });
    check(file->backend && !file->backend->ready() && reached->load() && file->opens == 0 && !root->backend->status().children_closed,
        "unacknowledged child object preparation keeps its actual parent borrow and submits no file open");
    enabled->store(false); check(f.finish() && file->record->verified() && file->opens == 0 && file->deletes == 0 && root->deletes == 1,
        "the exact unused child preparation reconciles before its borrowed parent can close");
}
void child_gate_closure() {
    Fixture f; auto root = f.directory(); auto original = std::make_shared<std::shared_ptr<IObservedFileObject>>();
    auto file = f.file(root, {}, true, [original](auto& o) {
        const auto retain = o.retain_original;
        const auto prepare = o.prepare;
        o.retain_original = [original, retain](auto backend) { const bool kept = retain(backend); if (kept) *original = backend; return kept; };
        o.prepare = [original, prepare](const auto& i) { const bool saved = prepare(i); if (i.api == FileObjectApi::Open && *original) (*original)->close_admission(); return saved; };
    });
    check(file->backend && !file->backend->ready() && file->opens == 0 && !root->backend->status().children_closed,
        "child gate closure after a saved open intent executes no namespace API and does not release the borrow prematurely");
    check(f.finish() && file->record->verified() && file->opens == 0 && file->deletes == 0 && root->deletes == 1,
        "the original child's exact NotSubmitted record permits its own borrow return and parent retirement");
}
void unused_child_plan() {
    Fixture f; auto root = f.directory(); DirectoryObserver o;
    std::shared_ptr<ControlCleanupDirectoryJournal> child; std::string error;
    check(root->backend && root->backend->ready() && f.admission->prepare_directory(f.kind, o, child, &error, root->record),
        "the original parent registers an independent child plan before any borrow or creation");
    if (!child) return;
    const auto state = root->backend->cleanup();
    check(!state.children_closed && root->deletes == 0 && root->closes == 0,
        "an unused but unsettled child plan prevents parent deletion and closure");
    check(f.finish() && child->verified() && root->deletes == 1 && root->closes == 1,
        "only the exact unused plan's retirement permits its original parent to close");
}
void parent_gate_closure() {
    Fixture f; auto root = f.directory(); FileObjectObserver o;
    std::shared_ptr<ControlCleanupFileJournal> child; std::string error;
    if (!root->backend || !root->backend->ready() || !f.admission->prepare_file_object(f.kind, FileObjectMode::Temporary, o, child, &error, root->record)) {
        check(false, "parent gate fixture prepares"); return;
    }
    std::atomic<unsigned> opens{0}; root->backend->close_admission();
    auto file = create_observed_child_file_object(FileObjectMode::Temporary, L"", std::move(o), &error,
        [&](const auto& i) -> std::optional<FileObjectResult> { if (i.api == FileObjectApi::Open) ++opens; return {}; });
    f.admission->accept_file_object(child, file, &error);
    check(file && !file->ready() && !opens && !root->backend->status().children_closed,
        "closing the original parent gate rejects child borrowing without submitting a namespace effect");
    check(f.finish() && child->verified() && !opens && root->deletes == 1 && root->closes == 1,
        "a refused parent borrow settles only its original unused child plan");
}
void borrow_codec_boundaries() {
    Fixture f; auto root = f.directory(); auto file = f.file(root); if (!file->preparation.borrowed_parent) { check(false, "borrow codec original binding captures"); return; }
    auto b = *file->preparation.borrowed_parent; std::vector<uint8_t> encoded; std::string error;
    check(encode_directory_borrow_binding(b, encoded, &error), "lineage codec contains the original lease, parent, child, process, handle and root identity");
    const auto saved = b.child.resource; b.child.resource = b.parent_resource;
    check(!encode_directory_borrow_binding(b, encoded, &error), "lineage codec rejects a child that aliases its parent resource"); b.child.resource = saved;
    const auto nonce = b.child.object; b.child.object = b.object;
    check(!encode_directory_borrow_binding(b, encoded, &error), "lineage codec rejects an aliased lease/child nonce"); b.child.object = nonce;
    b.root.identity.attributes |= FILE_ATTRIBUTE_REPARSE_POINT;
    check(!encode_directory_borrow_binding(b, encoded, &error), "lineage codec refuses reparse parent identity"); b.root.identity.attributes &= ~FILE_ATTRIBUTE_REPARSE_POINT;
    auto p = file->preparation; p.anchors.push_back(b.root);
    check(!encode_control_cleanup_file_preparation(p, f.kind, encoded, &error), "a borrowed child cannot claim ownership of the parent's raw handle as an anchor");
    p = file->preparation; p.borrowed_parent->child.kind = DirectoryChildKind::Directory;
    check(!encode_control_cleanup_file_preparation(p, f.kind, encoded, &error), "file preparation refuses a directory child binding");
    check(f.finish(), "borrow codec probes do not alter the original tree's cleanup obligations");
}
int unknown_child_write(const std::filesystem::path& base) {
    Fixture f; // Created separately, so move only this isolated fixture's path via the parent argument below.
    // The parent learns the actual child-owned directory through a plain marker
    // in its separate test-owned root; no production path or journal is adopted.
    { std::ofstream marker(base / "producer-root.txt"); marker << f.base.string(); }
    auto root = f.directory(); auto file = f.file(root, [](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api == FileObjectApi::Write) {
            DWORD count = 0; if (!WriteFile(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(i.handle)), "unknown", 7, &count, nullptr) || count != 7)
                throw std::runtime_error("isolated original child write did not complete");
            throw std::runtime_error("invoked original child write has no returned result");
        }
        return {};
    });
    if (!file->backend || !file->backend->ready()) return 10; size_t count = 0; std::string error;
    if (file->backend->write(bytes("unknown"), count, &error)) return 11;
    f.stop(); const auto sessions = f.journal->sessions();
    const auto resource = std::find_if(sessions[0].resources.begin(), sessions[0].resources.end(), [&](const auto& r) { return r.id == file->record->resource_id(); });
    if (resource == sessions[0].resources.end() || !resource->effect_pending || resource->effect_not_submitted || !resource->effect_result.empty() ||
        root->deletes || root->closes || file->record->verified() || root->backend->status().children_closed) return 12;
    std::_Exit(0);
}
int alias_child_handles(const std::filesystem::path& base) {
    Fixture f; { std::ofstream marker(base / "producer-root.txt"); marker << f.base.string(); }
    auto root = f.directory();
    auto sub = f.directory(root, [](const auto& i) -> std::optional<DirectoryResult> {
        if (i.api == DirectoryApi::Create) { DirectoryResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.executed = 1; r.information = 2; return r; } return {};
    });
    auto duplicate = f.directory(root, [](const auto& i) -> std::optional<DirectoryResult> {
        if (i.api == DirectoryApi::Create) {
            HANDLE copied = nullptr;
            if (!DuplicateHandle(GetCurrentProcess(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(i.handle)), GetCurrentProcess(), &copied, 0, FALSE, DUPLICATE_SAME_ACCESS))
                throw std::runtime_error("isolated parent identity duplicate failed");
            DirectoryResult r; r.sequence = i.sequence; r.api = i.api; r.handle = reinterpret_cast<uintptr_t>(copied); r.executed = 1; r.information = 2; return r;
        } return {};
    });
    auto file = f.file(root, [](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api == FileObjectApi::Open) { FileObjectResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.executed = 1; r.information = 2; return r; } return {};
    });
    if (!root->backend || !sub->backend || !duplicate->backend || !file->backend || sub->backend->ready() || duplicate->backend->ready() || file->backend->ready() ||
        sub->backend->status().created || duplicate->backend->status().identity_known || file->backend->status().opened) return 20;
    f.stop(); FILE_ID_INFO id{};
    if (!GetFileInformationByHandleEx(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(root->handle.load())), FileIdInfo, &id, sizeof(id)) ||
        root->deletes || root->closes || sub->deletes || sub->closes || duplicate->deletes || duplicate->closes || file->deletes || file->closes || root->backend->status().children_closed) return 21;
    std::_Exit(0);
}
void unknown_producer_death(bool aliases = false) {
    const auto base = chast_test::scratch_directory(aliases ? "tree-parent-alias-producer" : "tree-unknown-producer"); if (base.empty()) { check(false, "unknown tree child root creates"); return; }
    wchar_t exe[32768]{}; const auto size = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    if (!size || size >= std::size(exe)) { check(false, "current tree executable resolves"); return; }
    std::wstring command = L"\"" + std::wstring(exe) + (aliases ? L"\" --alias-child-handles \"" : L"\" --unknown-child-write \"") + base.wstring() + L"\"";
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) { check(false, "isolated tree producer starts"); return; }
    const auto waited = WaitForSingleObject(child.hProcess, 12000); DWORD exit = 99;
    if (waited != WAIT_OBJECT_0) { TerminateProcess(child.hProcess, 98); WaitForSingleObject(child.hProcess, 3000); }
    GetExitCodeProcess(child.hProcess, &exit); CloseHandle(child.hThread); CloseHandle(child.hProcess);
    if (waited != WAIT_OBJECT_0 || exit != 0) std::printf("     unknown producer wait=%lu exit=%lu\n", waited, exit);
    check(waited == WAIT_OBJECT_0 && exit == 0, aliases ? "child factories reject parent handle aliases without deleting or closing the actual original parent" :
        "unknown original child write holds parent/lease obligations through real producer death");
    std::ifstream marker(base / "producer-root.txt"); std::string producer_path; std::getline(marker, producer_path); marker.close();
    const auto producer = std::filesystem::path(producer_path);
    // The marker is test data, never a filesystem deletion instruction.
    const bool valid_root = !producer_path.empty() && producer.is_absolute() && producer.filename().wstring().starts_with(L"tree-borrow-") &&
        producer.parent_path() == base.parent_path();
    if (!valid_root) { check(false, "isolated producer root remains within the original test directory"); return; }
    ControlCleanupContext expected; expected.store.host_id = "tree-fixture"; expected.store.host_fingerprint = std::string(64, 'a'); std::string error;
    if (!capture_control_cleanup_process(expected, &error)) { check(false, "new tree reader identity captures"); return; }
    expected.runtime_id = std::string(32, '1'); expected.session_id = std::string(32, '2'); expected.connection_id = 1; expected.subject = "alice"; expected.revision.fill(8); expected.policy_serial = 17;
    std::shared_ptr<ControlCleanupJournal> reopened = ControlCleanupJournal::open((producer / "journal").wstring(), expected.store, &error);
    check(reopened != nullptr, "protected original lineage journal reopens after the child process lock releases");
    if (reopened) {
        const auto sessions = reopened->sessions(); bool unknown = false, lineage = false;
        if (!sessions.empty()) for (const auto& r : sessions[0].resources) {
            unknown |= r.prepared.size() > 4 && std::equal(r.prepared.begin(), r.prepared.begin() + 4, "CFO2") && r.effect_pending && !r.effect_not_submitted && r.effect_result.empty();
            lineage |= r.prepared.size() > 4 && std::equal(r.prepared.begin(), r.prepared.begin() + 4, "CLP1") && r.disposition != ControlCleanupDisposition::Verified;
        }
        check(!sessions.empty() && sessions[0].context.process_id == child.dwProcessId && unknown && lineage && !sessions[0].verified(),
            "reopening preserves the original process, unknown child effect and unresolved parent lineage instead of inventing completion");
        std::filesystem::path artifact;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(producer / "resources"))
            if (entry.is_regular_file()) artifact = entry.path();
        if (!aliases) {
            std::ifstream actual(artifact, std::ios::binary);
            const std::string content{std::istreambuf_iterator<char>(actual), std::istreambuf_iterator<char>()}; actual.close();
            check(!artifact.empty() && content == "unknown", "the unknown child artifact contains the bytes actually written before the original producer exited");
        }
        ControlCleanupCoordinator coordinator(reopened); const auto prepared = coordinator.prepare(expected, false);
        check(!prepared.error.ok() && !prepared.owner && (aliases ? std::filesystem::exists(producer / "resources") : !artifact.empty() && std::filesystem::exists(artifact)),
            "a new coordinator refuses old-process tree adoption without deleting the original pending artifacts");
        reopened.reset();
    }
    std::error_code ignored; std::filesystem::remove_all(producer, ignored); std::filesystem::remove_all(base, ignored);
}
void foreign_binding() {
    Fixture f; auto root = f.directory(); auto file = f.file(root, {}, true, [](auto& o) {
        const auto prepare = o.prepare_owner; o.prepare_owner = [prepare](const auto& original) { auto changed = original; changed.borrowed_parent->root.handle++;
            return prepare(changed); };
    });
    check(file->backend && !file->backend->ready() && file->opens == 0 && !root->backend->status().children_closed,
        "a prepared child cannot replace its retained original parent handle with a caller-supplied handle");
    check(f.finish() && file->record->verified() && file->opens == 0 && root->deletes == 1, "a rejected foreign child binding returns only its actual unused borrow");
}
void source_child() {
    Fixture f({}, Kind::FileSource); auto root = f.directory(); if (!root->backend || !root->backend->ready()) { check(false, "source root creates"); return; }
    const auto source = std::filesystem::path(root->backend->path()) / "source.bin"; { std::ofstream out(source); out << "original source"; }
    auto file = f.file(root); if (!file->backend || !file->backend->ready()) { check(false, "borrowed source opens"); return; }
    std::array<uint8_t, 20> output{}; size_t count = 0; std::string error;
    check(file->backend->read(output, count, &error) && count == 15 && !file->backend->write(bytes("x"), count, &error), "borrowed source remains read-only and uses the original parent's identity");
    f.stop(); check(wait([&] { return file->record->verified(); }) && file->deletes == 0 && file->closes == 1 && std::filesystem::exists(source) && !root->record->verified(),
        "source borrow returns after actual handle closure but cannot delete the fixture-owned source or nonempty parent");
    std::filesystem::remove(source); check(f.finish() && root->deletes >= 1 && root->closes == 1, "only the fixture's independent source removal makes the original parent empty and recoverable");
}
}
int wmain(int argc, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 3 && std::wstring(argv[1]) == L"--unknown-child-write") return unknown_child_write(argv[2]);
    if (argc == 3 && std::wstring(argv[1]) == L"--alias-child-handles") return alias_child_handles(argv[2]);
    if (argc == 2 && std::wstring(argv[1]) == L"--unknown-producer") { unknown_producer_death(); return failures ? 1 : 0; }
    named_tree(); named_boundaries(); named_staging_barrier();
    nested_tree(); independent_child_runner(); parent_busy_observation(); foreign_binding(); source_child(); child_gate_closure(); unused_child_plan(); parent_gate_closure(); borrow_codec_boundaries(); unknown_producer_death(); unknown_producer_death(true);
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        lease_preparation_failure(point); child_preparation_failure(point); lease_terminal_failure(point, 2); lease_terminal_failure(point, 3);
        for (unsigned phase = 0; phase != 3; ++phase) named_write_fault(point, phase);
    }
    return failures ? 1 : 0;
}
