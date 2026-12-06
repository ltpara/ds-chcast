#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <openssl/sha.h>
#include "chast/control_cleanup_admission.h"
#include "chast/file_transfer.h"
#include "chast/machine_state_security.h"
#include "test_workdir.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <thread>

namespace chast_test_receive {
using namespace chast;
using Kind = ControlCleanupResourceKind;
inline bool wait_original(const std::function<bool()>& read) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(7);
    while (!read() && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(5)); return read();
}
inline std::string utf8_original(const std::filesystem::path& p) { const auto value = p.u8string(); return {value.begin(), value.end()}; }
struct Receive {
    FileReceiveOptions options;
    FileReceiveObserver observer;
    std::shared_ptr<ControlCleanupFileJournal> file;
    std::shared_ptr<ControlCleanupReceiveJournal> journal;
    std::shared_ptr<IObservedFileObject> backend;
    std::unique_ptr<FileReceiver> receiver;
    FileCleanupObservation cleanup;
    FileObjectPreparation preparation;
    std::atomic<unsigned> opens{0}, writes{0}, flushes{0}, publishes{0}, deletes{0}, closes{0}, factories{0};
    std::atomic<unsigned> metadata_opens{0}, metadata_writes{0}, metadata_flushes{0}, metadata_deletes{0}, metadata_closes{0}, metadata_publishes{0};
    std::string metadata_object;
};
struct Life {
    std::mutex mutex;
    std::vector<std::shared_ptr<ControlCleanupReceiveJournal>> receives;
    std::atomic<bool> retired{false}, publication_closed{true};
};
struct Fixture {
    std::filesystem::path base, resources, store;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    std::unique_ptr<ControlCleanupCoordinator> coordinator;
    std::shared_ptr<ControlCleanupAdmission> admission;
    std::shared_ptr<Life> life = std::make_shared<Life>();
    std::shared_ptr<ControlCleanupBarrierJournal> barrier;
    std::shared_ptr<ControlCleanupDirectoryJournal> root_record, sub_record;
    std::shared_ptr<IObservedDirectory> root, sub;
    std::vector<std::shared_ptr<Receive>> receives;
    std::shared_ptr<std::atomic<bool>> aggregate = std::make_shared<std::atomic<bool>>(false);
    std::string generation = generate_control_cleanup_id();
    explicit Fixture(ControlCleanupJournalOptions options = {}, std::filesystem::path supplied = {}, ControlCleanupStoreIdentity identity = {}) {
        base = supplied.empty() ? chast_test::scratch_directory("observed-receiver-" + generate_control_cleanup_id()) : std::move(supplied);
        if (base.empty()) return;
        if (!std::filesystem::exists(base)) std::filesystem::create_directory(base);
        resources = base / "resources"; store = base / "journal"; std::filesystem::create_directory(resources);
        context.store.host_id = identity.host_id.empty() ? "observed-receiver-fixture" : identity.host_id;
        context.store.host_fingerprint = identity.host_fingerprint.empty() ? std::string(64, 'a') : identity.host_fingerprint;
        context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2'); context.connection_id = 1;
        context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17; std::string error;
        if (!capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(store.wstring(), &error)) return;
        journal = ControlCleanupJournal::open(store.wstring(), context.store, &error, std::move(options)); if (!journal) return;
        coordinator = std::make_unique<ControlCleanupCoordinator>(journal); admission = std::dynamic_pointer_cast<ControlCleanupAdmission>(coordinator->prepare(context, false).owner);
        if (!admission || !admission->begin_application().ok()) return;
        for (unsigned n = 2; n <= 13; ++n) { const auto kind = static_cast<Kind>(n); if (kind == Kind::Transport) continue;
            admission->attach_resource_proof(kind, [ready = aggregate, kind] { return ControlCleanupProof{true, kind != Kind::ClipboardStaging || ready->load(), {static_cast<uint8_t>(kind), 7}}; }); }
        if (!admission->prepare_cleanup_barrier(Kind::ClipboardStaging, 77, [state = life] {
            std::lock_guard lock(state->mutex); bool done = state->retired && state->publication_closed;
            std::vector<uint8_t> proof{'O','R','D','1',77};
            for (const auto& original : state->receives) { done &= original->verified(); const auto& object = original->binding().object; proof.insert(proof.end(), object.begin(), object.end()); }
            return CleanupBarrierProof{state->retired.load(), done, std::move(proof)};
        }, barrier, &error)) return;
        DirectoryObserver o; if (!admission->prepare_directory(Kind::ClipboardStaging, o, root_record, &error, {}, barrier)) return;
        root = create_observed_directory(resources, std::move(o), &error); admission->accept_directory(root_record, root, &error);
        if (!root || !root->ready() || !admission->prepare_directory(Kind::ClipboardStaging, o, sub_record, &error, root_record, barrier, L"Documents")) return;
        sub = create_observed_child_directory(std::move(o), &error); admission->accept_directory(sub_record, sub, &error);
    }
    std::shared_ptr<Receive> receive(const std::string& payload = "original receiver", uint32_t transfer = 31,
        FileObjectApiProvider provider = {}, const std::function<void(FileObjectObserver&)>& adjust_file = {},
        const std::function<void(FileReceiveObserver&)>& adjust_receive = {}, bool return_file = true, bool sidecar_required = false, FileObjectApiProvider sidecar_provider = {}) {
        auto value = std::make_shared<Receive>(); receives.push_back(value); if (!sub || !sub->ready()) return value;
        value->options.directory = utf8_original(root->path()); value->options.relative_path = "Documents";
        value->options.name = "payload-" + std::to_string(transfer) + ".bin"; value->options.transfer_id = transfer; value->options.size = payload.size();
        SHA256(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), value->options.sha256.data());
        FileReceiveOfferBinding offer; offer.transfer_id = transfer; offer.generation = generation; offer.size = payload.size(); offer.digest = value->options.sha256;
        offer.final_leaf = std::filesystem::path(value->options.name).wstring(); FileObjectObserver o; std::string error;
        if (!admission->prepare_staging_receive(offer, sub_record, barrier, o, value->file, value->observer, value->journal, &error, sidecar_required,
            [value, sidecar_provider](const auto& i) -> std::optional<FileObjectResult> {
                if (i.api == FileObjectApi::Open) { ++value->metadata_opens; value->metadata_object = i.object_id; }
                if (i.api == FileObjectApi::Write) ++value->metadata_writes; if (i.api == FileObjectApi::Flush) ++value->metadata_flushes;
                if (i.api == FileObjectApi::Delete) ++value->metadata_deletes; if (i.api == FileObjectApi::Close) ++value->metadata_closes;
                if (i.api == FileObjectApi::Publish) ++value->metadata_publishes;
                return sidecar_provider ? sidecar_provider(i) : std::optional<FileObjectResult>{};
            }, sidecar_required ? root_record : std::shared_ptr<ControlCleanupDirectoryJournal>{})) {
            std::printf("     receive prepare: %s\n", error.c_str()); return value;
        }
        { std::lock_guard lock(life->mutex); life->receives.push_back(value->journal); }
        const auto prepare = o.prepare_owner; o.prepare_owner = [value, prepare](const auto& p) { value->preparation = p; return prepare(p); };
        if (adjust_file) adjust_file(o); if (adjust_receive) adjust_receive(value->observer);
        value->receiver = FileReceiver::create_observed(value->options, value->observer, [value, o, provider, return_file](auto error) mutable {
            ++value->factories; value->backend = create_observed_child_file_object(FileObjectMode::Staging, L"", std::move(o), error,
                [value, provider](const auto& i) -> std::optional<FileObjectResult> {
                    if (i.api == FileObjectApi::Open) ++value->opens; if (i.api == FileObjectApi::Write) ++value->writes; if (i.api == FileObjectApi::Flush) ++value->flushes;
                    if (i.api == FileObjectApi::Publish) ++value->publishes; if (i.api == FileObjectApi::Delete) ++value->deletes; if (i.api == FileObjectApi::Close) ++value->closes;
                    return provider ? provider(i) : std::optional<FileObjectResult>{};
                }); return return_file ? value->backend : std::shared_ptr<IObservedFileObject>{};
        }, &error, &value->cleanup);
        if (!value->receiver) std::printf("     receive create: %s\n", error.c_str()); return value;
    }
    void stop() {
        life->retired = true; if (!admission) return; InputCleanupStatus input; input.thread_joined = true;
        QuicTransportCleanupStatus transport; transport.started = transport.permissions_closed = transport.connection_closed = transport.callbacks_drained = transport.streams_closed = true;
        admission->observe_cleanup(input, transport);
    }
    bool finish() { aggregate->store(true); stop(); return coordinator && wait_original([&] { return coordinator->retained() == 0; }); }
    ~Fixture() { life->publication_closed = true; finish(); receives.clear(); admission.reset(); coordinator.reset(); sub.reset(); root.reset(); journal.reset();
        if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); } }
};
} // namespace chast_test_receive
