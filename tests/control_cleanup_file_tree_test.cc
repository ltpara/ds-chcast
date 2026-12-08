#define NOMINMAX
#include <windows.h>
#include <openssl/sha.h>
#include "chast/control_cleanup_file_tree.h"
#include "chast/machine_state_security.h"
#include "test_workdir.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <thread>

namespace {
using namespace chast;
using Kind = ControlCleanupResourceKind;
int failures = 0;
void check(bool value, const char* text) { std::printf("%s %s\n", value ? "PASS" : "FAIL", text); if (!value) ++failures; }
bool wait(const std::function<bool()>& read) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (!read() && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(5)); return read();
}
std::filesystem::path path(const std::string& utf8) { return std::filesystem::u8path(utf8); }
struct Lifetime {
    std::mutex mutex;
    std::vector<FileReceiveCallObservation> calls;
    std::atomic<bool> retired{false}, publication_drained{true};
};
struct Fixture {
    std::filesystem::path base, resources, store;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    std::unique_ptr<ControlCleanupCoordinator> coordinator;
    std::shared_ptr<ControlCleanupAdmission> admission;
    std::shared_ptr<ControlCleanupBarrierJournal> barrier;
    std::shared_ptr<Lifetime> lifetime = std::make_shared<Lifetime>();
    std::vector<std::shared_ptr<Lifetime>> lifetimes{lifetime};
    std::vector<std::shared_ptr<ControlCleanupBarrierJournal>> barriers;
    std::vector<std::shared_ptr<ControlCleanupFileTree>> trees;
    std::vector<std::unique_ptr<FileReceiver>> receivers;
    std::vector<FileCleanupObservation> cleanups;
    std::atomic<unsigned> creates{0}, opens{0}, publishes{0};
    DirectoryApiProvider directory_api;
    explicit Fixture(ControlCleanupJournalOptions options = {}, DirectoryApiProvider directory_provider = {}) : directory_api(std::move(directory_provider)) {
        base = chast_test::scratch_directory("original-file-tree-" + generate_control_cleanup_id()); if (base.empty()) return;
        resources = base / "resources"; store = base / "journal"; std::filesystem::create_directory(resources);
        context.store.host_id = "original-file-tree-fixture"; context.store.host_fingerprint = std::string(64, 'a');
        context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2'); context.connection_id = 1;
        context.subject = "alice"; context.revision.fill(9); context.policy_serial = 18; std::string error;
        if (!capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(store.wstring(), &error)) return;
        journal = ControlCleanupJournal::open(store.wstring(), context.store, &error, std::move(options)); if (!journal) return;
        coordinator = std::make_unique<ControlCleanupCoordinator>(journal);
        admission = std::dynamic_pointer_cast<ControlCleanupAdmission>(coordinator->prepare(context, false).owner);
        if (!admission || !admission->begin_application().ok()) return;
        for (unsigned n = 2; n <= 13; ++n) { const auto kind = static_cast<Kind>(n); if (kind == Kind::Transport) continue;
            admission->attach_resource_proof(kind, [kind] { return ControlCleanupProof{true, true, {static_cast<uint8_t>(kind), 8}}; }); }
        admission->prepare_cleanup_barrier(Kind::ClipboardStaging, 78, [life = lifetime] {
            std::vector<FileReceiveCallObservation> calls; { std::lock_guard lock(life->mutex); calls = life->calls; }
            bool complete = life->retired && life->publication_drained; std::vector<uint8_t> proof{'O','T','L','1'};
            for (const auto& call : calls) { const auto status = call.status(); complete &= status.complete();
                proof.insert(proof.end(), status.binding.object.begin(), status.binding.object.end()); }
            return CleanupBarrierProof{life->retired.load(), complete, std::move(proof)};
        }, barrier, &error);
        if (barrier) barriers.push_back(barrier);
    }
    // A second clipboard list is a second original generation with its own
    // lifetime observations; the first list keeps its own.
    std::shared_ptr<ControlCleanupBarrierJournal> next_barrier(const std::shared_ptr<Lifetime>& life, uint64_t generation) {
        std::shared_ptr<ControlCleanupBarrierJournal> created; std::string error; if (!admission || !life) return {};
        if (!admission->prepare_cleanup_barrier(Kind::ClipboardStaging, generation, [life] {
            std::vector<FileReceiveCallObservation> calls; { std::lock_guard lock(life->mutex); calls = life->calls; }
            bool complete = life->retired && life->publication_drained; std::vector<uint8_t> proof{'O','T','L','1'};
            for (const auto& call : calls) { const auto status = call.status(); complete &= status.complete();
                proof.insert(proof.end(), status.binding.object.begin(), status.binding.object.end()); }
            return CleanupBarrierProof{life->retired.load(), complete, std::move(proof)};
        }, created, &error) || !created) { std::printf("     barrier: %s\n", error.c_str()); return {}; }
        barriers.push_back(created); lifetimes.push_back(life); return created;
    }
    std::shared_ptr<ControlCleanupFileTree> tree(const std::shared_ptr<ControlCleanupBarrierJournal>& generation) {
        std::string error; auto value = ControlCleanupFileTree::create(admission, resources, generation, &error,
            [this](const auto& intent) -> std::optional<DirectoryResult> {
                if (intent.api == DirectoryApi::Create) ++creates;
                return directory_api ? directory_api(intent) : std::optional<DirectoryResult>{};
            }, [this](const auto& intent) -> std::optional<FileObjectResult> {
                if (intent.api == FileObjectApi::Open) ++opens; if (intent.api == FileObjectApi::Publish) ++publishes; return {};
            });
        trees.push_back(value); if (!value || !value->ready()) std::printf("     tree create: %s\n", error.c_str()); return value;
    }
    std::shared_ptr<ControlCleanupFileTree> tree() { return tree(barrier); }
    FileReceiveOptions offer(const std::shared_ptr<ControlCleanupFileTree>& tree, uint32_t transfer = 51) {
        FileReceiveOptions options; if (!tree) return options;
        options.directory = tree->directory(); options.relative_path = "Documents/Reports"; options.name = "payload.bin"; options.transfer_id = transfer;
        const std::string bytes = "original tree receiver"; options.size = bytes.size(); SHA256(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), options.sha256.data()); return options;
    }
    FileReceiver* receive(const std::shared_ptr<ControlCleanupFileTree>& tree, const FileReceiveOptions& options,
                          const std::shared_ptr<Lifetime>& generation = {}) {
        if (!tree) return nullptr; const auto owner = generation ? generation : lifetime;
        std::string error; FileCleanupObservation cleanup;
        auto receiver = tree->receive(options, &error, &cleanup); cleanups.push_back(cleanup);
        if (!receiver) { std::printf("     tree receive: %s\n", error.c_str()); return nullptr; }
        { std::lock_guard lock(owner->mutex); owner->calls.push_back(receiver->observe_receive_calls()); }
        const auto original = receiver.get(); receivers.push_back(std::move(receiver)); return original;
    }
    void stop() {
        for (const auto& life : lifetimes) if (life) life->retired = true;
        if (!admission) return;
        InputCleanupStatus input; input.thread_joined = true; QuicTransportCleanupStatus transport;
        transport.started = transport.permissions_closed = transport.connection_closed = transport.callbacks_drained = transport.streams_closed = true;
        admission->observe_cleanup(input, transport);
    }
    bool finish() { stop(); return coordinator && wait([&] { return coordinator->retained() == 0; }); }
    ~Fixture() { lifetime->publication_drained = true; finish(); receivers.clear(); cleanups.clear(); trees.clear();
        admission.reset(); coordinator.reset(); journal.reset(); if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); } }
};
bool finish_receiver(FileReceiver* receiver, std::string& final) {
    const std::string bytes = "original tree receiver"; std::string error;
    return receiver && receiver->write(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &error) && receiver->finish(final, &error);
}
void actual_table() {
    Fixture f; auto tree = f.tree(); if (!tree || !tree->ready()) { check(false, "original table root creates"); return; }
    std::string error;
    check(tree->ensure_directory("Documents/Reports", &error) && f.creates == 3 &&
        tree->ensure_directory("documents/REPORTS", &error) && tree->ensure_directory("Documents", &error) && f.creates == 3,
        "case aliases reuse only original table directories and never issue another native Create");
    const std::string unicode = "Documents/\xe6\x8a\xa5\xe5\x91\x8a/\xf0\x9f\x93\x81";
    check(tree->ensure_directory(unicode, &error) && tree->ensure_directory("Empty", &error) && f.creates == 6,
        "the original table atomically builds Unicode nested directories and metadata-only empty folders");
    auto options = f.offer(tree); options.cancelled = [tree] { return !tree->ready(); };
    auto receiver = f.receive(tree, options); std::string final;
    check(finish_receiver(receiver, final) && f.creates == 6 && f.opens == 2 && f.publishes == 1,
        "the actual receiver borrows its original table parent and publishes the exact durable offer");
    bool documents_clean = true;
    for (const auto& entry : std::filesystem::directory_iterator(path(tree->directory()) / "Documents" / "Reports")) documents_clean &= entry.path().filename() == "payload.bin";
    check(documents_clean && !final.empty(), "the delivered original folder contains the payload and no private sidecar artifacts");
    auto duplicate = tree->receive(options, &error);
    check(!duplicate && f.opens == 2 && f.creates == 6, "a repeated transfer in the same original tree cannot create another receiver file or sidecar");
    if (!final.empty()) {
        const auto copied = f.base / "published-copy.bin"; const bool copied_ok = CopyFileW(path(final).c_str(), copied.c_str(), TRUE) != FALSE;
        std::ifstream in(copied, std::ios::binary); const std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        check(copied_ok && bytes == "original tree receiver", "Windows CopyFileW reads the actual published file while its original producer HANDLE stays held");
    }
    check(f.finish() && f.admission->verified() && !tree->ready() && !std::filesystem::exists(path(tree->directory())) &&
        std::all_of(f.cleanups.begin(), f.cleanups.end(), [](const auto& cleanup) { return cleanup.complete(); }),
        "the original tree, unused duplicate plans, receivers and borrowed native objects all retire without a lifetime cycle");
}
void foreign_paths() {
    Fixture f; auto tree = f.tree(); if (!tree || !tree->ready()) { check(false, "foreign path fixture root creates"); return; }
    const auto foreign = path(tree->directory()) / "Foreign", folder = path(tree->directory()) / "External";
    { std::ofstream file(foreign, std::ios::binary); file << "independent entry"; } std::filesystem::create_directory(folder);
    std::string error;
    check(!tree->ensure_directory("Foreign", &error) && f.creates == 2 && !tree->ensure_directory("foreign", &error) && f.creates == 2 && std::filesystem::is_regular_file(foreign),
        "a colliding file is preserved and the table never replays or adopts the failed original directory plan");
    check(!tree->ensure_directory("External/Child", &error) && f.creates == 3 && std::filesystem::is_directory(folder) && !std::filesystem::exists(folder / "Child"),
        "an existing foreign directory cannot lend a parent HANDLE or acquire a descendant from this tree");
    f.stop(); check(!wait([&] { return f.coordinator->retained() == 0; }) && std::filesystem::exists(foreign) && std::filesystem::exists(folder),
        "unknown children keep the original root pending and are not enumerated away during durable cleanup");
    // Remove only these two fixture-created foreign entries after proving they
    // were preserved. Product cleanup never owns or removes them.
    std::filesystem::remove(foreign); std::filesystem::remove(folder);
    check(f.finish() && f.admission->verified(), "the original root retires after its independently owned fixture entries are removed");
}
void invalid_requests() {
    Fixture f; auto tree = f.tree(); if (!tree || !tree->ready()) { check(false, "invalid request fixture root creates"); return; }
    std::string error; bool refused = true;
    for (const auto& relative : {"../escape", "A//B", "A./B", "NUL/B", "C:/drive", "A/\xff"}) refused &= !tree->ensure_directory(relative, &error);
    auto options = f.offer(tree); options.directory += "/another-root"; refused &= !tree->receive(options, &error);
    options = f.offer(tree); options.allow_resume = true; refused &= !tree->receive(options, &error);
    options = f.offer(tree); options.overwrite = true; refused &= !tree->receive(options, &error);
    options = f.offer(tree); options.cancelled = [] { return true; }; refused &= !tree->receive(options, &error);
    check(refused && f.creates == 1 && !f.opens, "unsafe paths, a substituted root, unsupported adoption and cancellation execute no directory or file factories");
    check(f.finish() && f.admission->verified(), "refused requests leave only the original empty root and its own lifetime obligation");
}
void creation_ack_loss(ControlCleanupWritePoint point) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false), armed = std::make_shared<std::atomic<bool>>(true);
    auto creates = std::make_shared<std::atomic<unsigned>>(0);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) {
        if (enabled->load() && at == point) { reached->store(true); return false; } return true;
    };
    Fixture f(options, [enabled, creates, armed](const auto& intent) -> std::optional<DirectoryResult> {
        if (intent.api == DirectoryApi::Create && ++*creates == 2 && armed->exchange(false)) enabled->store(true); return {};
    });
    auto tree = f.tree(); if (!tree || !tree->ready()) { check(false, "creation acknowledgement fixture root creates"); return; }
    std::string error;
    check(!tree->ensure_directory("Documents/Reports", &error) && reached->load() && f.creates == 2 &&
        std::filesystem::is_directory(path(tree->directory()) / "Documents") && !std::filesystem::exists(path(tree->directory()) / "Documents" / "Reports"),
        "an actual named Create with a lost durable result retains its original table node and cannot authorize a descendant");
    check(!tree->ensure_directory("documents/Reports", &error) && f.creates == 2,
        "a repeated path lookup cannot replay Create or replace the pending original node after acknowledgement loss");
    enabled->store(false); check(f.finish() && f.admission->verified() && f.creates == 2,
        "the original native Create result reconciles and the pending table retires without repeating creation");
}
void generation_lifetime() {
    Fixture f; auto first = f.tree(), second = f.tree(); if (!first || !second || !first->ready() || !second->ready()) { check(false, "generation fixture roots create"); return; }
    auto one = f.receive(first, f.offer(first, 55)), two = f.receive(second, f.offer(second, 55)); std::string a, b;
    check(first->generation() != second->generation() && first->directory() != second->directory() && finish_receiver(one, a) && finish_receiver(two, b) && f.opens == 4,
        "the same transfer ID in distinct original tree generations retains two separate native receiver associations");
    f.lifetime->publication_drained = false; f.stop();
    check(wait([&] { return one && two && one->observe_receive_calls().status().complete() && two->observe_receive_calls().status().complete(); }) &&
        !f.barrier->verified() && f.coordinator->retained() == 1 && std::filesystem::exists(path(a)) && std::filesystem::exists(path(b)),
        "original receiver exit does not delete either published generation while the actual publication lifetime remains held");
    const auto count = f.creates.load(); std::string error;
    check(!first->ensure_directory("Late", &error) && f.creates == count, "retired original parent gates reject late table expansion without a native Create");
    f.lifetime->publication_drained = true; check(f.finish() && f.admission->verified() && !std::filesystem::exists(path(a)) && !std::filesystem::exists(path(b)),
        "only the original publication exit lets both original generations and their exact trees retire");
}
void held_directory_creation() {
    std::atomic<unsigned> count{0}; std::atomic<bool> entered{false}, release{false}, created{false};
    Fixture f({}, [&](const auto& intent) -> std::optional<DirectoryResult> {
        if (intent.api == DirectoryApi::Create && ++count == 2) { entered = true; while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1)); } return {};
    });
    auto tree = f.tree(); if (!tree || !tree->ready()) { check(false, "held directory fixture root creates"); return; }
    std::thread worker([&] { std::string error; created = tree->ensure_directory("Documents/Reports", &error); });
    const bool started = wait([&] { return entered.load(); }); f.stop();
    const auto begin = std::chrono::steady_clock::now(); const bool ready = tree->ready(); const auto elapsed = std::chrono::steady_clock::now() - begin;
    check(started && !ready && elapsed < std::chrono::milliseconds(100) && f.coordinator->retained() == 1 && f.creates == 2,
        "tree inspection and retirement do not wait for the actual held original directory Create to return");
    release = true; worker.join();
    check(!created && f.finish() && f.admission->verified() && f.creates == 2,
        "the original held Create result retires after returning and cannot authorize a late descendant");
}
void replaced_generation_retirement() {
    Fixture f;
    auto replacement = std::make_shared<Lifetime>();
    auto second_barrier = f.next_barrier(replacement, 91);
    auto first = f.tree(), second = f.tree(second_barrier);
    if (!first || !second || !first->ready() || !second->ready() || !second_barrier) { check(false, "replaced generation fixture roots create"); return; }
    auto one = f.receive(first, f.offer(first, 55)), two = f.receive(second, f.offer(second, 56), replacement);
    std::string published, replacement_published;
    if (!finish_receiver(one, published) || !finish_receiver(two, replacement_published)) { check(false, "replaced generation fixture publishes both lists"); return; }
    // The viewer replaces its clipboard list. Only the first generation stops
    // being reachable; the original session and its second list keep running.
    f.lifetime->retired = true; std::string error;
    f.lifetime->publication_drained = false;
    const bool retired = f.admission->retire_staging_tree(f.barrier, &error);
    if (!retired) std::printf("     retire: %s\n", error.c_str());
    const auto observation = f.admission->observe_staging_tree(f.barrier);
    const auto pending = observation.status();
    check(retired && pending.observed && !observation.complete() && !pending.calls_drained && !pending.worker_joined &&
        std::filesystem::exists(path(published)) && std::filesystem::exists(path(first->directory())),
        "a replaced list stays pending and preserves its tree until the publication callback drains");
    const auto count = f.creates.load();
    check(!first->ensure_directory("Late", &error) && f.creates == count,
        "the retired generation refuses late table expansion without another native Create");
    check(second->ensure_directory("Later", &error) && f.creates == count + 1,
        "the online session still stages its replacement list while the earlier generation retires");
    f.lifetime->publication_drained = true;
    bool done = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(45);
    while (!done && std::chrono::steady_clock::now() < deadline) {
        f.admission->retry(); done = observation.complete();
        if (!done) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(done && !std::filesystem::exists(path(published)) && !std::filesystem::exists(path(first->directory())),
        "the replaced generation deletes its own published payload and tree while the session stays online");
    check(std::filesystem::exists(path(replacement_published)) && second->ready() && !second_barrier->verified(),
        "the replacement generation keeps its payload and its own unverified lifetime barrier");
    check(observation.status().disposition == FileCleanupDisposition::Removed && !f.admission->verified(),
        "an early generation retirement reports a removed disposition and never publishes the owner's final one");
    check(f.finish() && f.admission->verified() && !std::filesystem::exists(path(replacement_published)) &&
        !std::filesystem::exists(path(second->directory())),
        "the original session retires the replacement generation once both generations are actually gone");
    const auto late_observation = f.admission->observe_staging_tree(f.barrier);
    check(late_observation.status().complete() && late_observation.status().disposition == FileCleanupDisposition::Removed,
        "a completed generation remains exactly observable after it leaves the active retry index");
}
void completed_generation_churn() {
    Fixture f;
    std::vector<FileCleanupObservation> terminal;
    bool all_retired = true;
    for (uint64_t i = 0; i != 16; ++i) {
        auto life = std::make_shared<Lifetime>();
        life->retired = true;
        const auto barrier = f.next_barrier(life, 1000 + i);
        const auto tree = f.tree(barrier);
        if (!barrier || !tree || !tree->ready()) { all_retired = false; break; }
        std::string error;
        const bool began = f.admission->retire_staging_tree(barrier, &error);
        const auto observation = f.admission->observe_staging_tree(barrier);
        const bool done = began && wait([&] {
            (void)f.admission->retry();
            return observation.complete();
        });
        all_retired &= done && observation.status().disposition == FileCleanupDisposition::Removed &&
            !std::filesystem::exists(path(tree->directory()));
        terminal.push_back(observation);
    }
    check(all_retired && terminal.size() == 16 &&
        std::all_of(terminal.begin(), terminal.end(), [](const auto& observation) {
            return observation.status().complete() && observation.status().disposition == FileCleanupDisposition::Removed;
        }), "repeated completed generations leave the active retry index while retaining each exact terminal observation");
    check(f.finish() && f.admission->verified(),
        "the bounded active-generation index does not prevent the original session from proving every generation");
}
}
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    actual_table(); foreign_paths(); invalid_requests();
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) creation_ack_loss(point);
    generation_lifetime(); held_directory_creation(); replaced_generation_retirement(); completed_generation_churn(); return failures ? 1 : 0;
}
