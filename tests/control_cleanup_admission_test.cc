#define NOMINMAX
#include "chast/control_cleanup_admission.h"
#include "chast/machine_state_security.h"
#include "chast/security.h"
#include "../src/host/block_input_owner.h"
#include "../src/host/shared_wallpaper.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <thread>

namespace {
using namespace chast;
using Kind = ControlCleanupResourceKind;
int failures = 0;
void check(bool value, const char* message) {
    std::cout << (value ? "PASS " : "FAIL ") << message << '\n'; if (!value) ++failures;
}
struct Fixture {
    std::filesystem::path base, root;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    Fixture(ControlCleanupJournalOptions options = {}) {
        wchar_t temp[32768]{};
        auto count = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
        if (!count || count >= std::size(temp)) return;
        base = std::filesystem::path(temp) / ("cleanup-admission-" + random_token(16)); root = base / "journal";
        std::error_code ec; std::filesystem::create_directories(base, ec); std::string error;
        context.store.host_id = "admission-fixture"; context.store.host_fingerprint = std::string(64, 'a');
        context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2'); context.connection_id = 1;
        context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17;
        if (ec || !capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(root.wstring(), &error)) return;
        journal = ControlCleanupJournal::open(root.wstring(), context.store, &error, std::move(options));
        if (!journal) std::cout << error << '\n';
    }
    ~Fixture() { journal.reset(); if (!base.empty()) { std::error_code ec; std::filesystem::remove_all(base, ec); } }
};
QuicTransportCleanupStatus transport() {
    QuicTransportCleanupStatus s;
    s.started = s.permissions_closed = s.connection_closed = s.callbacks_drained = s.streams_closed = true;
    return s;
}
InputCleanupStatus input() { InputCleanupStatus s; s.thread_joined = true; return s; }
auto owner(const QuicAdmissionResult& result) { return std::dynamic_pointer_cast<ControlCleanupAdmission>(result.owner); }
void attach_all(const std::shared_ptr<ControlCleanupAdmission>& admission, const std::shared_ptr<std::atomic<bool>>& power) {
    for (unsigned i = static_cast<unsigned>(Kind::BlockInput); i <= static_cast<unsigned>(Kind::Power); ++i) {
        const auto kind = static_cast<Kind>(i); if (kind == Kind::Transport) continue;
        check(admission->attach_resource_proof(kind, [power, kind] {
            if (kind == Kind::Power && !power->load()) return ControlCleanupProof{true, false, {1}};
            return ControlCleanupProof{true, true, {static_cast<uint8_t>(kind), 1}};
        }), "original backend proof attaches exactly once per scope");
    }
}
void test_aborted_handshake() {
    Fixture f; if (!f.journal) { check(false, "aborted-handshake fixture opened"); return; }
    ControlCleanupCoordinator coordinator(f.journal);
    auto prepared = coordinator.prepare(f.context, true); auto admission = owner(prepared);
    check(prepared.error.ok() && admission && f.journal->sessions()[0].resources.size() == 13,
        "every resource scope is durable before the transport can admit input");
    if (!admission) return;
    check(admission->input_observer().prepare && !admission->verified(), "desktop admission supplies the durable input boundary");
    check(admission->begin_cleanup().ok() && admission->observe_cleanup({}, transport()).ok() && !admission->verified(),
        "transport close alone never proves input cleanup for an aborted handshake");
    check(admission->observe_cleanup(input(), transport()).ok() && admission->verified() && f.journal->sessions()[0].verified(),
        "actual stop barriers settle an unused handshake without inventing application effects");
    const auto sequence = f.journal->sequence();
    check(admission->begin_cleanup().ok() && admission->observe_cleanup(input(), transport()).ok() &&
        f.journal->sequence() == sequence, "duplicate retirement observations do not create duplicate journal transitions");
}
void test_recovery_status_is_read_only() {
    Fixture f; if (!f.journal) { check(false, "recovery status fixture opened"); return; }
    ControlCleanupCoordinator coordinator(f.journal);
    const auto before = coordinator.recovery_status();
    check(before.journal_available && before.scan_complete && before.pending_lineages == 0 &&
        before.pending_sessions == 0 && before.pending_resources == 0 &&
        before.producer_observation_complete && before.all_producers_exited &&
        !before.recovery_ready && f.journal->sequence() == 0,
        "empty durable store reports a complete read-only scan without creating recovery work");
    const auto prepared = coordinator.prepare(f.context, false);
    const auto during = coordinator.recovery_status();
    check(prepared.error.ok() && during.journal_available && during.scan_complete &&
        during.retained_owners == 1 && during.pending_lineages == 0 &&
        !during.recovery_ready && f.journal->sessions().size() == 1,
        "an owner retained by the live coordinator is excluded from restart recovery status");
}
void test_preparation_publication_failures() {
    for (const int at : {1, 2, 3, 8, 13, 14}) {
        for (const auto point : {ControlCleanupWritePoint::Staged, ControlCleanupWritePoint::Published}) {
            int record = 0; bool enabled = false, fired = false;
            ControlCleanupJournalOptions options;
            options.write_checkpoint = [&](auto current) {
                if (current == ControlCleanupWritePoint::Staged) ++record;
                if (enabled && !fired && record == at && current == point) { fired = true; return false; }
                return true;
            };
            Fixture f(options); if (!f.journal) { check(false, "failure fixture opened"); continue; }
            ControlCleanupCoordinator coordinator(f.journal); enabled = true;
            auto prepared = coordinator.prepare(f.context, true); auto admission = owner(prepared);
            check(!prepared.error.ok() && fired && admission && coordinator.retained() == 1,
                "failed admission retains its original owner even when the session/resource already published");
            enabled = false; if (!admission) continue;
            check(admission->observe_cleanup(input(), transport()).ok() && admission->verified(),
                "unsubmitted preparation failure reconciles and retires after actual QUIC barriers");
            check(!f.journal->requires_reopen(), "live recovery clears uncertainty without giving away the writer lock");
        }
    }
}
void test_application_start_failure() {
    int writes = 0; bool enabled = false;
    ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto point) {
        if (enabled && point == ControlCleanupWritePoint::Published && ++writes == 4) return false;
        return true;
    };
    Fixture f(options); if (!f.journal) return;
    ControlCleanupCoordinator coordinator(f.journal); auto prepared = coordinator.prepare(f.context, false); auto admission = owner(prepared);
    if (!admission) { check(false, "application fixture prepared"); return; }
    enabled = true;
    check(!admission->begin_application().ok(), "partial application scope publication vetoes every application backend");
    enabled = false;
    check(admission->observe_cleanup(input(), transport()).ok() && admission->verified(),
        "partially published scope intents remain provably unused and can retire");
}
void test_uncertain_input_retirement() {
    bool enabled = false; int writes = 0;
    ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto point) {
        if (enabled && point == ControlCleanupWritePoint::Published && ++writes == 2) return false;
        return true;
    };
    Fixture f(options); if (!f.journal) return;
    ControlCleanupCoordinator coordinator(f.journal); auto prepared = coordinator.prepare(f.context, true); auto admission = owner(prepared);
    if (!admission) return;
    enabled = true;
    check(!admission->begin_cleanup().ok(), "published input retirement reports the injected uncertainty");
    enabled = false;
    check(admission->observe_cleanup(input(), transport()).ok() && admission->verified(),
        "input adapter reconciles its original retirement instead of rejecting a duplicate transition");
}
void test_retained_backend_proofs() {
    Fixture f; if (!f.journal) return;
    ControlCleanupCoordinator coordinator(f.journal); auto prepared = coordinator.prepare(f.context, false); auto admission = owner(prepared);
    if (!admission) return;
    check(admission->begin_application().ok(), "all application scopes start before the backend is called");
    auto released = std::make_shared<std::atomic<bool>>(false); attach_all(admission, released);
    check(admission->observe_cleanup(input(), transport()).ok() && !admission->verified(),
        "complete input/transport/media cannot substitute for a failed power cleanup");
    const auto context = admission->context(); admission.reset(); prepared.owner.reset();
    check(coordinator.retained() == 1 && f.journal->sessions()[0].context == context,
        "original context and original backend owners survive QUIC/viewer object departure");
    released->store(true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (coordinator.retained() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    check(coordinator.retained() == 0 && f.journal->sessions()[0].verified(),
        "background writer persists the eventual original backend proof without UI polling");
}
void test_old_owner_is_not_adopted() {
    Fixture f; if (!f.journal) return;
    std::string error; check(f.journal->begin(f.context, &error), "old process obligation committed");
    ControlCleanupCoordinator coordinator(f.journal); auto context = f.context;
    context.runtime_id = std::string(32, '3'); context.session_id = std::string(32, '4'); ++context.connection_id;
    const auto prepared = coordinator.prepare(context, false);
    check(!prepared.owner && !prepared.error.ok() && f.journal->sessions().size() == 1 &&
        f.journal->sessions()[0].context == f.context, "new runtime cannot adopt or settle an unowned old obligation");
}
void test_typed_power_cannot_use_scope_proof() {
    Fixture f; if (!f.journal) return;
    ControlCleanupCoordinator coordinator(f.journal); auto prepared = coordinator.prepare(f.context, false); auto admission = owner(prepared);
    if (!admission || !admission->begin_application().ok()) { check(false, "typed power application begins"); return; }
    std::string error; PowerRequestObserver observer;
    check(admission->prepare_power_request(true, observer, &error), "typed power object prepares before the backend is allocated");
    auto release = std::make_shared<std::atomic<bool>>(false);
    auto request = create_observed_session_power_request(true, &error, std::move(observer), [release](const auto& i) {
        if (i.api == PowerRequestApi::Create) return PowerRequestApiReturn{0x101, 0};
        if (i.api == PowerRequestApi::Clear && !release->load()) return PowerRequestApiReturn{0, ERROR_ACCESS_DENIED};
        return PowerRequestApiReturn{1, 0};
    });
    check(!!request, "actual retained power backend starts with a synthetic OS boundary");
    auto generic_success = std::make_shared<std::atomic<bool>>(true); attach_all(admission, generic_success);
    check(admission->observe_cleanup(input(), transport()).ok() && !admission->verified(),
        "a successful aggregate power scope proof cannot settle a still-held actual request");
    const auto states = f.journal->sessions();
    check(states.size() == 1 && states[0].resources.size() == 14 && std::count_if(states[0].resources.begin(), states[0].resources.end(), [](const auto& r) {
        return r.kind == Kind::Power && r.disposition != ControlCleanupDisposition::Verified;
    }) == 2, "scope and actual power object remain separate outstanding obligations");
    request.reset(); admission.reset(); prepared.owner.reset();
    release->store(true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (coordinator.retained() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    check(coordinator.retained() == 0 && f.journal->sessions()[0].verified(),
        "original typed backend survives departing callers and eventually verifies its object and scope");
}
void test_typed_power_preparation_and_retirement_race() {
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        bool enabled = false, fired = false; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto at) { if (enabled && !fired && at == point) { fired = true; return false; } return true; };
        Fixture f(options); if (!f.journal) return;
        ControlCleanupCoordinator coordinator(f.journal); auto prepared = coordinator.prepare(f.context, false); auto admission = owner(prepared);
        if (!admission || !admission->begin_application().ok()) return;
        std::string error; PowerRequestObserver observer; enabled = true;
        check(!admission->prepare_power_request(true, observer, &error) && fired && !observer.prepare,
            "uncommitted object preparation returns no factory authorization");
        enabled = false; attach_all(admission, std::make_shared<std::atomic<bool>>(true));
        check(admission->observe_cleanup(input(), transport()).ok() && admission->verified(),
            "original unbound power preparation retires after either prepublication or published failure");
    }
    Fixture f; if (!f.journal) return;
    ControlCleanupCoordinator coordinator(f.journal); auto prepared = coordinator.prepare(f.context, false); auto admission = owner(prepared);
    if (!admission || !admission->begin_application().ok()) return;
    std::string error; PowerRequestObserver observer; unsigned calls = 0;
    check(admission->prepare_power_request(true, observer, &error) && admission->begin_cleanup().ok(), "retirement wins before the original power factory can bind");
    auto request = create_observed_session_power_request(true, &error, std::move(observer), [&](const auto&) { ++calls; return PowerRequestApiReturn{1, 0}; });
    check(!request && calls == 0, "retired admission refuses backend retention before any power API");
    attach_all(admission, std::make_shared<std::atomic<bool>>(true));
    check(admission->observe_cleanup(input(), transport()).ok() && admission->verified(),
        "retirement race preserves an explicit unused object proof and completes its original scope");
}
class ForeignPower final : public ISessionPowerRequest {
public:
    PowerCleanupStatus cleanup() override { return {true, true, true, true, {}}; }
};
void test_typed_power_factory_identity() {
    for (const bool bound : {false, true}) {
        Fixture f; if (!f.journal) return;
        ControlCleanupCoordinator coordinator(f.journal); auto prepared = coordinator.prepare(f.context, false); auto admission = owner(prepared);
        if (!admission || !admission->begin_application().ok()) { check(false, "power identity application begins"); continue; }
        std::string error; PowerRequestObserver observer;
        if (!admission->prepare_power_request(true, observer, &error)) { check(false, "power identity object prepares"); continue; }
        auto closes = std::make_shared<std::atomic<unsigned>>(0);
        std::shared_ptr<ISessionPowerRequest> original;
        if (bound) {
            original = create_observed_session_power_request(true, &error, std::move(observer), [closes](const auto& i) {
                if (i.api == PowerRequestApi::Close) ++*closes;
                return PowerRequestApiReturn{i.api == PowerRequestApi::Create ? 0x808u : 1u, 0};
            });
            check(original && admission->accept_power_request(original, &error), "factory returns the backend retained before its actual API");
        }
        auto foreign = std::make_shared<ForeignPower>(); std::weak_ptr<ISessionPowerRequest> retained = foreign;
        check(!admission->accept_power_request(foreign, &error) && !error.empty(), "factory cannot substitute an unregistered power object");
        foreign.reset();
        check(!retained.expired(), "rejected factory object stays retained with its protocol failure");
        attach_all(admission, std::make_shared<std::atomic<bool>>(true));
        check(admission->observe_cleanup(input(), transport()).ok() && !admission->verified(),
            "generic success and a foreign empty-looking object cannot complete the original scope");
        const auto sessions = f.journal->sessions();
        check(sessions.size() == 1 && sessions[0].resources.size() == 14 &&
            std::any_of(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& r) {
                return r.id == 29 && r.disposition != ControlCleanupDisposition::Verified;
            }) && closes->load() == (bound ? 1u : 0u),
            "registered original backend can close while the protocol failure remains independently pending");
    }
}
void test_power_contexts_are_independent() {
    Fixture f; if (!f.journal) return;
    ControlCleanupCoordinator coordinator(f.journal); auto alice_result = coordinator.prepare(f.context, false); auto alice = owner(alice_result);
    auto bob_context = f.context; bob_context.session_id = std::string(32, '4'); bob_context.subject = "bob"; ++bob_context.connection_id;
    auto bob_result = coordinator.prepare(bob_context, false); auto bob = owner(bob_result);
    if (!alice || !bob || !alice->begin_application().ok() || !bob->begin_application().ok()) {
        check(false, "two original power contexts begin independently"); return;
    }
    auto release_alice = std::make_shared<std::atomic<bool>>(false);
    std::string error; PowerRequestObserver alice_observer, bob_observer;
    if (!alice->prepare_power_request(true, alice_observer, &error) || !bob->prepare_power_request(true, bob_observer, &error)) {
        check(false, "two original power objects prepare"); return;
    }
    auto alice_request = create_observed_session_power_request(true, &error, std::move(alice_observer), [release_alice](const auto& i) {
        if (i.api == PowerRequestApi::Clear && !release_alice->load()) return PowerRequestApiReturn{0, ERROR_ACCESS_DENIED};
        return PowerRequestApiReturn{i.api == PowerRequestApi::Create ? 0x901u : 1u, 0};
    });
    auto bob_request = create_observed_session_power_request(true, &error, std::move(bob_observer), [](const auto& i) {
        return PowerRequestApiReturn{i.api == PowerRequestApi::Create ? 0x902u : 1u, 0};
    });
    check(alice_request && bob_request && alice->accept_power_request(alice_request, &error) && bob->accept_power_request(bob_request, &error),
        "both factories bind only their original admission's backend");
    auto success = std::make_shared<std::atomic<bool>>(true); attach_all(alice, success); attach_all(bob, success);
    check(alice->observe_cleanup(input(), transport()).ok() && bob->observe_cleanup(input(), transport()).ok() &&
        !alice->verified() && bob->verified(), "Bob's successful power cleanup never settles Alice's failed request");
    release_alice->store(true); coordinator.retry();
    check(alice->verified() && coordinator.retained() == 0 && f.journal->sessions().size() == 2 &&
        f.journal->sessions()[0].verified() && f.journal->sessions()[1].verified(),
        "Alice completes only after her own original backend releases its request");
}
void test_typed_block_retains_original_thread() {
    Fixture f; if (!f.journal) return;
    ControlCleanupCoordinator coordinator(f.journal); auto prepared = coordinator.prepare(f.context, false); auto admission = owner(prepared);
    if (!admission || !admission->begin_application().ok()) { check(false, "typed block application begins"); return; }
    std::string error; BlockInputObserver observer;
    if (!admission->prepare_block_input(observer, &error)) { check(false, "typed block object allocates"); return; }
    auto release = std::make_shared<std::atomic<bool>>(false), same_thread = std::make_shared<std::atomic<bool>>(true);
    auto thread = std::make_shared<std::atomic<DWORD>>(0);
    auto backend = BlockInputOwner::create_observed(std::move(observer), &error, [release, same_thread, thread](const auto& i) {
        if (!thread->load()) thread->store(GetCurrentThreadId());
        if (thread->load() != GetCurrentThreadId() || i.thread.thread_id != GetCurrentThreadId()) same_thread->store(false);
        return BlockInputApiReturn{!i.block && !release->load() ? 0u : 2u, !i.block && !release->load() ? ERROR_ACCESS_DENIED : 0u, {}};
    });
    check(backend && backend->change(true, &error), "original typed block backend owns a synthetic block");
    attach_all(admission, std::make_shared<std::atomic<bool>>(true));
    check(admission->observe_cleanup(input(), transport()).ok() && !admission->verified(),
        "complete aggregate scopes cannot settle the actual blocked thread");
    const auto states = f.journal->sessions();
    check(states.size() == 1 && states[0].resources.size() == 14 && std::count_if(states[0].resources.begin(), states[0].resources.end(), [](const auto& r) {
        return r.kind == Kind::BlockInput && r.disposition != ControlCleanupDisposition::Verified;
    }) == 2, "original scope and actual thread remain separate pending obligations");
    backend.reset(); admission.reset(); prepared.owner.reset(); release->store(true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    while (coordinator.retained() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    check(coordinator.retained() == 0 && same_thread->load() && f.journal->sessions()[0].verified(),
        "departed callers leave the original thread retained until its own release and join prove completion");
}
void test_block_retirement_before_factory() {
    Fixture f; if (!f.journal) return;
    ControlCleanupCoordinator coordinator(f.journal); auto prepared = coordinator.prepare(f.context, false); auto admission = owner(prepared);
    if (!admission || !admission->begin_application().ok()) return;
    BlockInputObserver observer; std::string error; unsigned calls = 0;
    check(admission->prepare_block_input(observer, &error) && admission->begin_cleanup().ok(), "retirement wins before the block factory retains its backend");
    auto backend = BlockInputOwner::create_observed(std::move(observer), &error, [&](const auto&) { ++calls; return BlockInputApiReturn{2, 0, {}}; });
    check(!backend && calls == 0, "retired admission prevents thread start and any BlockInput call");
    attach_all(admission, std::make_shared<std::atomic<bool>>(true));
    check(admission->observe_cleanup(input(), transport()).ok() && admission->verified(), "unused original block factory can retire without inventing a thread or API outcome");
}
void test_power_and_block_children_are_independent() {
    Fixture f; if (!f.journal) return;
    ControlCleanupCoordinator coordinator(f.journal); auto prepared = coordinator.prepare(f.context, false); auto admission = owner(prepared);
    if (!admission || !admission->begin_application().ok()) return;
    std::string error; PowerRequestObserver power_observer; BlockInputObserver block_observer;
    if (!admission->prepare_power_request(true, power_observer, &error) || !admission->prepare_block_input(block_observer, &error)) {
        check(false, "shared admission allocates both typed children"); return;
    }
    auto release_power = std::make_shared<std::atomic<bool>>(false);
    auto power = create_observed_session_power_request(true, &error, std::move(power_observer), [release_power](const auto& i) {
        if (i.api == PowerRequestApi::Clear && !release_power->load()) return PowerRequestApiReturn{0, ERROR_ACCESS_DENIED};
        return PowerRequestApiReturn{i.api == PowerRequestApi::Create ? 0xabcdu : 2u, 0};
    });
    auto block = BlockInputOwner::create_observed(std::move(block_observer), &error, [](const auto&) { return BlockInputApiReturn{2, 0, {}}; });
    check(power && block && admission->accept_power_request(power, &error) && block->change(true, &error),
        "one original admission can hold independent actual power and BlockInput objects");
    attach_all(admission, std::make_shared<std::atomic<bool>>(true));
    admission->observe_cleanup(input(), transport());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!block->durable_cleanup().complete() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    coordinator.retry(); const auto states = f.journal->sessions();
    check(states.size() == 1 && states[0].resources.size() == 15 && !admission->verified() &&
        std::any_of(states[0].resources.begin(), states[0].resources.end(), [](const auto& r) { return r.id == 64 && r.kind == Kind::Power && r.disposition != ControlCleanupDisposition::Verified; }) &&
        std::any_of(states[0].resources.begin(), states[0].resources.end(), [](const auto& r) { return r.id == 65 && r.kind == Kind::BlockInput && r.disposition == ControlCleanupDisposition::Verified; }),
        "unique child IDs keep completed BlockInput separate from the still-held power request");
    release_power->store(true); coordinator.retry();
    check(admission->verified() && f.journal->sessions()[0].verified(), "session finishes only when both original actual resources prove their own cleanup");
}
struct WallpaperDesktop {
    std::mutex mutex;
    std::wstring current = L"original-shared.jpg";
    std::atomic<unsigned> removes{0}, restores{0}, successes{0};
    std::atomic<bool> fail_restore{false}, exact{true};
    WallpaperApiReturn call(const std::shared_ptr<ControlCleanupJournal>& journal, const WallpaperIntent& i) {
        std::vector<uint8_t> encoded; std::string error; const auto sessions = journal->sessions(); bool saved = false;
        if (encode_control_cleanup_wallpaper_intent(i, encoded, &error)) for (const auto& s : sessions)
            for (const auto& r : s.resources) if (r.kind == Kind::Wallpaper && r.id >= 64 && r.effect_pending &&
                r.effect_sequence == i.sequence && r.effect_intent == encoded) saved = true;
        if (!saved) exact = false;
        std::lock_guard lock(mutex);
        if (i.api == WallpaperApi::Capture || i.api == WallpaperApi::QueryCurrent) return {2, 0, current};
        if (i.api == WallpaperApi::Remove) { ++removes; current.clear(); return {2, 0, {}}; }
        ++restores;
        if (fail_restore) return {0, ERROR_ACCESS_DENIED, {}};
        current = i.target; ++successes; return {2, 0, {}};
    }
};
bool wait_wallpaper(const std::function<bool()>& ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    while (!ready() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return ready();
}
SharedWallpaper::DurableBaseline wallpaper_baseline(const std::shared_ptr<ControlCleanupAdmission>& admission,
    const std::shared_ptr<ControlCleanupJournal>& journal, const std::shared_ptr<WallpaperDesktop>& desktop, std::string* error) {
    SharedWallpaper::DurableBaseline baseline; WallpaperObserver observer;
    if (!admission->prepare_wallpaper_baseline(observer, baseline.journal, error)) return baseline;
    baseline.backend = create_observed_wallpaper_removal(std::move(observer), error,
        [journal, desktop](const auto& i) { return desktop->call(journal, i); });
    if (!admission->accept_wallpaper_baseline(baseline.journal, baseline.backend, error)) baseline.backend.reset();
    return baseline;
}
void test_wallpaper_shared_original_contexts() {
    Fixture f; if (!f.journal) { check(false, "shared wallpaper store opens"); return; }
    ControlCleanupCoordinator coordinator(f.journal); auto a_result = coordinator.prepare(f.context, false); auto alice = owner(a_result);
    auto bob_context = f.context; bob_context.session_id = std::string(32, '4'); bob_context.subject = "bob";
    ++bob_context.connection_id; bob_context.revision.fill(9); bob_context.policy_serial = 18;
    auto b_result = coordinator.prepare(bob_context, false); auto bob = owner(b_result);
    if (!alice || !bob || !alice->begin_application().ok() || !bob->begin_application().ok()) { check(false, "shared original wallpaper contexts begin"); return; }
    SharedWallpaper pool; auto desktop = std::make_shared<WallpaperDesktop>(); std::string error;
    std::shared_ptr<ControlCleanupWallpaperLeaseJournal> a_journal, b_journal; SharedWallpaper::RetainLease a_retain, b_retain;
    if (!alice->prepare_wallpaper_lease(a_journal, a_retain, &error) || !bob->prepare_wallpaper_lease(b_journal, b_retain, &error)) {
        check(false, "independent wallpaper membership preparations allocate"); return;
    }
    auto first = pool.acquire_durable([&](auto* message) { return wallpaper_baseline(alice, f.journal, desktop, message); }, a_journal, a_retain, &error);
    auto second = pool.acquire_durable([&](auto*) { check(false, "Bob cannot replace Alice's shared baseline"); return SharedWallpaper::DurableBaseline{}; }, b_journal, b_retain, &error);
    check(first && second && desktop->removes == 1 && desktop->exact,
        "two original sessions durably acquire their own leases on exactly one actual baseline");
    if (!first || !second) return;
    check(!pool.acquire_observed([](auto*) { return std::shared_ptr<IObservedWallpaperRemoval>{}; }, &error),
        "older observed acquisition cannot add an unjournaled member to the durable shared counter");
    const auto sessions = f.journal->sessions(); const auto& bob_resource = sessions[1].resources.back();
    check(sessions.size() == 2 && sessions[0].resources.size() == 15 && sessions[1].resources.size() == 14 &&
        sessions[1].context == bob_context && bob_resource.prepared.size() > 180 &&
        std::search(bob_resource.prepared.begin(), bob_resource.prepared.end(), f.context.subject.begin(), f.context.subject.end()) != bob_resource.prepared.end(),
        "Bob's preparation retains Alice's baseline locator while his own context/revision/serial remain independent");
    auto first_observation = first->observe(), second_observation = second->observe(); first->restore(&error); first.reset();
    attach_all(alice, std::make_shared<std::atomic<bool>>(true)); alice->observe_cleanup(input(), transport());
    check(wait_wallpaper([&] { return a_journal->verified(); }) && first_observation.complete() && !alice->verified() && desktop->restores == 0,
        "Alice releases only her own lease and cannot restore or verify the baseline still held by Bob");
    desktop->fail_restore = true; second->restore(&error); second.reset();
    attach_all(bob, std::make_shared<std::atomic<bool>>(true)); bob->observe_cleanup(input(), transport());
    check(wait_wallpaper([&] { return desktop->restores != 0; }) && !second_observation.complete() && !alice->verified() && !bob->verified(),
        "the last lease and original baseline remain independently pending after failed restoration");
    alice.reset(); bob.reset(); a_result.owner.reset(); b_result.owner.reset(); desktop->fail_restore = false;
    check(wait_wallpaper([&] { return coordinator.retained() == 0; }) && desktop->successes == 1 && desktop->removes == 1 && desktop->exact &&
        f.journal->sessions()[0].verified() && f.journal->sessions()[1].verified(),
        "departed callers retain original shared owners until one actual restoration and both original contexts verify");
}
void test_wallpaper_lease_result_failure(bool release, ControlCleanupWritePoint point) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), fault = std::make_shared<std::atomic<bool>>(false);
    auto staged = std::make_shared<std::atomic<unsigned>>(0);
    const unsigned failed_record = release ? 2 : 3;
    ControlCleanupJournalOptions options;
    options.write_checkpoint = [enabled, fault, staged, point, failed_record](auto at) {
        if (!enabled->load()) return true;
        if (at == ControlCleanupWritePoint::Staged) ++*staged;
        if (!fault->load() && staged->load() == failed_record && at == point) { fault->store(true); return false; }
        return !fault->load();
    };
    Fixture f(options); if (!f.journal) { check(false, "wallpaper lease result store opens"); return; }
    ControlCleanupCoordinator coordinator(f.journal); auto result = coordinator.prepare(f.context, false); auto admission = owner(result);
    if (!admission || !admission->begin_application().ok()) { check(false, "lease result application begins"); return; }
    auto desktop = std::make_shared<WallpaperDesktop>(); std::string error;
    std::shared_ptr<ControlCleanupWallpaperLeaseJournal> record; SharedWallpaper::RetainLease retain;
    if (!admission->prepare_wallpaper_lease(record, retain, &error)) { check(false, "lease result owner allocates"); return; }
    auto baseline = wallpaper_baseline(admission, f.journal, desktop, &error); SharedWallpaper pool;
    if (!release) enabled->store(true);
    auto lease = pool.acquire_durable([baseline](auto*) { return baseline; }, record, retain, &error);
    check(!!lease, "faulted shared membership retains an actual original lease owner"); if (!lease) return;
    const auto observation = lease->observe();
    if (release) { admission->begin_cleanup(); staged->store(0); enabled->store(true); }
    lease->restore(&error); lease.reset();
    check(wait_wallpaper([&] { return fault->load(); }) && !observation.complete() && !record->verified() && desktop->removes == 1,
        "lost actual acquire/release counter result cannot settle the original wallpaper membership");
    attach_all(admission, std::make_shared<std::atomic<bool>>(true)); admission->observe_cleanup(input(), transport());
    admission.reset(); result.owner.reset(); enabled->store(false); fault->store(false);
    check(wait_wallpaper([&] { return coordinator.retained() == 0; }) && record->verified() && desktop->removes == 1 &&
        desktop->successes == 1 && desktop->exact && f.journal->sessions()[0].verified(),
        "original counter result reconciles after caller departure without reacquiring or releasing a second lease");
    const auto states = f.journal->sessions();
    const auto found = std::find_if(states[0].resources.begin(), states[0].resources.end(), [&](const auto& r) { return r.id == record->resource_id(); });
    check(found != states[0].resources.end() && found->effect_result.size() == 29 && found->effect_result[5] == 1 &&
        found->effect_result[13] == 0 && found->effect_result[21] == 2,
        "final original release records exactly count 1 to 0 and generation 2 after the original acquisition");
    const auto finalized_resource = found == states[0].resources.end() ? ControlCleanupResource{} : *found;
    const auto sequence_before_extra_effect = f.journal->sequence();
    uint64_t extra_sequence = 0;
    const bool reacquire_after_release = record->prepare_effect(true, 0, 3, extra_sequence, &error);
    const bool release_after_release = record->prepare_effect(false, 1, 3, extra_sequence, &error);
    const auto after_extra_effect = f.journal->sessions();
    const ControlCleanupResource* after_extra_resource = nullptr;
    if (!after_extra_effect.empty()) {
        const auto resource = std::find_if(after_extra_effect[0].resources.begin(), after_extra_effect[0].resources.end(),
            [&](const auto& item) { return item.id == record->resource_id(); });
        if (resource != after_extra_effect[0].resources.end()) after_extra_resource = &*resource;
    }
    check(!reacquire_after_release && !release_after_release && f.journal->sequence() == sequence_before_extra_effect &&
        after_extra_resource && *after_extra_resource == finalized_resource,
        "the production lease journal rejects acquire/release after its verified release without appending history");
}
void test_wallpaper_membership_retention_acknowledgment() {
    for (const bool retained : {false, true}) {
        Fixture f; if (!f.journal) { check(false, "wallpaper retention store opens"); return; }
        ControlCleanupCoordinator coordinator(f.journal); auto result = coordinator.prepare(f.context, false); auto admission = owner(result);
        if (!admission || !admission->begin_application().ok()) { check(false, "wallpaper retention application begins"); return; }
        auto desktop = std::make_shared<WallpaperDesktop>(); std::string error;
        std::shared_ptr<ControlCleanupWallpaperLeaseJournal> record; SharedWallpaper::RetainLease retain;
        if (!admission->prepare_wallpaper_lease(record, retain, &error)) { check(false, "wallpaper retention membership allocates"); return; }
        auto baseline = wallpaper_baseline(admission, f.journal, desktop, &error); SharedWallpaper pool;
        auto lease = pool.acquire_durable([baseline](auto*) { return baseline; }, record, [retain, retained](auto original) {
            if (retained) retain(original); throw std::runtime_error("original wallpaper membership retention acknowledgment lost"); return false;
        }, &error);
        check(lease && desktop->removes == 1, "lost membership retention still preserves the original baseline and no counter acquisition");
        lease.reset(); attach_all(admission, std::make_shared<std::atomic<bool>>(true)); admission->observe_cleanup(input(), transport());
        check(wait_wallpaper([&] { return coordinator.retained() == 0; }) && desktop->successes == 1 && record->verified(),
            "retained or never-bound original membership retires without inventing a counter effect");
        auto next_context = f.context; next_context.session_id = std::string(32, '6'); ++next_context.connection_id;
        auto next_result = coordinator.prepare(next_context, false); auto next = owner(next_result);
        if (!next || !next->begin_application().ok()) { check(false, "post-retention original admission begins"); continue; }
        std::shared_ptr<ControlCleanupWallpaperLeaseJournal> next_record; SharedWallpaper::RetainLease next_retain;
        if (!next->prepare_wallpaper_lease(next_record, next_retain, &error)) { check(false, "post-retention membership allocates"); continue; }
        auto next_lease = pool.acquire_durable([&](auto* message) { return wallpaper_baseline(next, f.journal, desktop, message); }, next_record, next_retain, &error);
        check(next_lease && desktop->removes == 2,
            "a separately restored original baseline can be replaced only after its verified outcome refreshes the empty shared pool");
        next_lease.reset(); attach_all(next, std::make_shared<std::atomic<bool>>(true)); next->observe_cleanup(input(), transport());
        check(wait_wallpaper([&] { return coordinator.retained() == 0; }) && desktop->successes == 2 && desktop->exact,
            "the replacement uses a fresh baseline and its own exact acquisition/release records");
    }
}
void test_wallpaper_membership_preparation_failure(bool intent, ControlCleanupWritePoint point) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), fired = std::make_shared<std::atomic<bool>>(false);
    auto staged = std::make_shared<std::atomic<unsigned>>(0);
    ControlCleanupJournalOptions options;
    options.write_checkpoint = [enabled, fired, staged, intent, point](auto at) {
        if (!enabled->load()) return true;
        if (at == ControlCleanupWritePoint::Staged) ++*staged;
        if (!fired->load() && staged->load() == (intent ? 2u : 1u) && at == point) { fired->store(true); return false; }
        return !fired->load();
    };
    Fixture f(options); if (!f.journal) { check(false, "membership preparation fault store opens"); return; }
    ControlCleanupCoordinator coordinator(f.journal); auto result = coordinator.prepare(f.context, false); auto admission = owner(result);
    if (!admission || !admission->begin_application().ok()) { check(false, "membership preparation fault application begins"); return; }
    std::string error; auto desktop = std::make_shared<WallpaperDesktop>();
    std::shared_ptr<ControlCleanupWallpaperLeaseJournal> record; SharedWallpaper::RetainLease retain;
    if (!admission->prepare_wallpaper_lease(record, retain, &error)) { check(false, "membership preparation fault owner allocates"); return; }
    auto baseline = wallpaper_baseline(admission, f.journal, desktop, &error); SharedWallpaper pool; enabled->store(true);
    auto lease = pool.acquire_durable([baseline](auto*) { return baseline; }, record, retain, &error);
    check(lease && fired->load() && !lease->observe().complete() && !record->verified() && desktop->removes == 1,
        "unacknowledged membership preparation or acquire intent never increments the shared counter");
    lease.reset(); attach_all(admission, std::make_shared<std::atomic<bool>>(true)); admission->observe_cleanup(input(), transport());
    enabled->store(false);
    check(wait_wallpaper([&] { coordinator.retry(); return coordinator.retained() == 0; }) && record->verified() &&
        desktop->successes == 1 && desktop->exact, "unused membership preparation recovers and the actual baseline restores without a counter release");
    const auto sessions = f.journal->sessions(); const auto& resources = sessions[0].resources;
    const auto saved = std::find_if(resources.begin(), resources.end(), [&](const auto& r) { return r.id == record->resource_id(); });
    check(saved == resources.end() ? (!intent && point == ControlCleanupWritePoint::Written) :
        (saved->effect_sequence == (intent ? 1u : 0u) && (intent ?
            (saved->effect_not_submitted && saved->effect_result == std::vector<uint8_t>({'C', 'I', 'V', '1'})) : saved->effect_result.empty())),
        "saved failed preparation describes only the original unused membership and never invents a counter result");
}
void test_wallpaper_retirement_before_counter() {
    auto enabled = std::make_shared<std::atomic<bool>>(false), closed = std::make_shared<std::atomic<bool>>(false);
    auto staged = std::make_shared<std::atomic<unsigned>>(0);
    auto retained = std::make_shared<std::weak_ptr<IControlCleanupWallpaperLeaseOwner>>();
    ControlCleanupJournalOptions options;
    options.write_checkpoint = [enabled, closed, staged, retained](auto at) {
        if (!enabled->load()) return true;
        if (at == ControlCleanupWritePoint::Staged) ++*staged;
        if (staged->load() == 2 && at == ControlCleanupWritePoint::Published) {
            if (auto original = retained->lock()) { original->close_admission(); closed->store(true); }
        }
        return true;
    };
    Fixture f(options); if (!f.journal) { check(false, "counter retirement store opens"); return; }
    ControlCleanupCoordinator coordinator(f.journal); auto result = coordinator.prepare(f.context, false); auto admission = owner(result);
    if (!admission || !admission->begin_application().ok()) { check(false, "counter retirement application begins"); return; }
    std::string error; auto desktop = std::make_shared<WallpaperDesktop>();
    std::shared_ptr<ControlCleanupWallpaperLeaseJournal> record; SharedWallpaper::RetainLease retain;
    if (!admission->prepare_wallpaper_lease(record, retain, &error)) { check(false, "counter retirement owner allocates"); return; }
    auto baseline = wallpaper_baseline(admission, f.journal, desktop, &error); SharedWallpaper pool; enabled->store(true);
    auto lease = pool.acquire_durable([baseline](auto*) { return baseline; }, record, [retain, retained](auto original) {
        *retained = original; return retain(original);
    }, &error);
    enabled->store(false);
    const auto original = retained->lock();
    check(lease && original && closed->load() && !original->status().acquired,
        "ordinary gate closure after durable acquire intent prevents the actual counter increment");
    lease.reset(); attach_all(admission, std::make_shared<std::atomic<bool>>(true)); admission->observe_cleanup(input(), transport());
    check(wait_wallpaper([&] { coordinator.retry(); return coordinator.retained() == 0; }) && desktop->successes == 1 && desktop->exact,
        "retired original membership records NotSubmitted and restores its unused actual baseline");
    const auto sessions = f.journal->sessions(); const auto& resources = sessions[0].resources;
    const auto saved = std::find_if(resources.begin(), resources.end(), [&](const auto& r) { return r.id == record->resource_id(); });
    check(saved != resources.end() && saved->effect_sequence == 1 && saved->effect_not_submitted &&
        saved->effect_result == std::vector<uint8_t>({'C', 'I', 'V', '1'}),
        "a published acquire intent vetoed before the counter has no fabricated acquire or release result");
}
class ForeignWallpaper final : public IObservedWallpaperRemoval {
public:
    std::atomic<unsigned> cleanup_calls{0};
    bool active() const override { return false; }
    bool restore(std::string*) override { ++cleanup_calls; return true; }
    WallpaperObjectCleanupStatus durable_status() const override {
        WallpaperObjectCleanupStatus s; s.observed = s.effects_known = s.ordinary_closed = true; return s;
    }
    WallpaperObjectCleanupStatus durable_cleanup() override { ++cleanup_calls; return durable_status(); }
    void close_admission() override {}
};
void test_wallpaper_factory_identity() {
    for (const bool bound : {false, true}) {
        Fixture f; if (!f.journal) { check(false, "wallpaper identity store opens"); return; }
        ControlCleanupCoordinator coordinator(f.journal); auto result = coordinator.prepare(f.context, false); auto admission = owner(result);
        if (!admission || !admission->begin_application().ok()) { check(false, "wallpaper identity application begins"); return; }
        std::string error; WallpaperObserver observer; auto desktop = std::make_shared<WallpaperDesktop>();
        std::shared_ptr<ControlCleanupWallpaperLeaseJournal> lease; SharedWallpaper::RetainLease retain;
        std::shared_ptr<ControlCleanupWallpaperJournal> baseline;
        if (!admission->prepare_wallpaper_lease(lease, retain, &error) || !admission->prepare_wallpaper_baseline(observer, baseline, &error)) {
            check(false, "wallpaper identity original children prepare"); continue;
        }
        std::shared_ptr<IObservedWallpaperRemoval> original;
        if (bound) original = create_observed_wallpaper_removal(std::move(observer), &error,
            [journal = f.journal, desktop](const auto& i) { return desktop->call(journal, i); });
        auto foreign = std::make_shared<ForeignWallpaper>(); std::weak_ptr<ForeignWallpaper> rejected = foreign;
        check(!admission->accept_wallpaper_baseline(baseline, foreign, &error) && !error.empty(),
            "wallpaper factory cannot replace the original retained baseline with an empty-looking foreign object");
        foreign.reset(); attach_all(admission, std::make_shared<std::atomic<bool>>(true)); admission->observe_cleanup(input(), transport());
        if (bound) check(wait_wallpaper([&] { coordinator.retry(); return baseline->verified(); }) && desktop->successes == 1,
            "factory identity rejection still restores only the actual original baseline");
        const auto rejected_backend = rejected.lock();
        check(rejected_backend && rejected_backend->cleanup_calls == 0 && !admission->verified(),
            "foreign backend remains retained as a protocol failure and generic success never cleans or settles it");
    }
}
void test_wallpaper_cannot_adopt_runtime() {
    Fixture f; if (!f.journal) { check(false, "wallpaper runtime isolation store opens"); return; }
    ControlCleanupCoordinator coordinator(f.journal); auto a_result = coordinator.prepare(f.context, false); auto alice = owner(a_result);
    auto other = f.context; other.session_id = std::string(32, '4'); other.runtime_id = std::string(32, '5'); ++other.connection_id;
    auto b_result = coordinator.prepare(other, false); auto bob = owner(b_result);
    if (!alice || !bob || !alice->begin_application().ok() || !bob->begin_application().ok()) {
        check(false, "wallpaper runtime isolation application scopes begin"); return;
    }
    std::string error; auto desktop = std::make_shared<WallpaperDesktop>(); SharedWallpaper pool;
    std::shared_ptr<ControlCleanupWallpaperLeaseJournal> first_record, second_record; SharedWallpaper::RetainLease first_retain, second_retain;
    if (!alice->prepare_wallpaper_lease(first_record, first_retain, &error) || !bob->prepare_wallpaper_lease(second_record, second_retain, &error)) {
        check(false, "wallpaper runtime isolation memberships allocate"); return;
    }
    auto first = pool.acquire_durable([&](auto* message) { return wallpaper_baseline(alice, f.journal, desktop, message); }, first_record, first_retain, &error);
    auto second = pool.acquire_durable([](auto*) { return SharedWallpaper::DurableBaseline{}; }, second_record, second_retain, &error);
    check(first && second && !error.empty() && !second->observe().complete() && desktop->removes == 1,
        "another runtime in the same process cannot adopt the original baseline or acquire an unowned counter");
    second.reset(); attach_all(bob, std::make_shared<std::atomic<bool>>(true)); bob->observe_cleanup(input(), transport());
    check(wait_wallpaper([&] { coordinator.retry(); return bob->verified(); }) && desktop->restores == 0 && !alice->verified(),
        "rejected runtime can settle only its unused membership while the original viewer keeps its baseline");
    first.reset(); attach_all(alice, std::make_shared<std::atomic<bool>>(true)); alice->observe_cleanup(input(), transport());
    check(wait_wallpaper([&] { coordinator.retry(); return coordinator.retained() == 0; }) && desktop->successes == 1 && desktop->exact,
        "only the original runtime's actual last release restores and verifies the baseline");
}
void test_directory_runners_and_scope_barrier() {
    Fixture f; if (!f.journal) { check(false, "directory admission store opens"); return; }
    const auto parent = f.base / "resources"; std::filesystem::create_directory(parent);
    ControlCleanupCoordinator coordinator(f.journal);
    auto a_result = coordinator.prepare(f.context, false); auto alice = owner(a_result);
    auto other = f.context; other.session_id = std::string(32, '3'); other.connection_id = 2; other.subject = "bob";
    auto b_result = coordinator.prepare(other, false); auto bob = owner(b_result);
    if (!alice || !bob || !alice->begin_application().ok() || !bob->begin_application().ok()) { check(false, "directory original applications begin"); return; }
    auto scope_ready = std::make_shared<std::atomic<bool>>(false);
    for (unsigned n = static_cast<unsigned>(Kind::BlockInput); n <= static_cast<unsigned>(Kind::Power); ++n) {
        const auto kind = static_cast<Kind>(n); if (kind == Kind::Transport) continue;
        alice->attach_resource_proof(kind, [scope_ready, kind] {
            return ControlCleanupProof{true, kind != Kind::ClipboardStaging || scope_ready->load(), {static_cast<uint8_t>(kind), 7}};
        });
    }
    attach_all(bob, std::make_shared<std::atomic<bool>>(true));
    DirectoryObserver a_observer, sibling_observer, b_observer; std::string error;
    std::shared_ptr<ControlCleanupDirectoryJournal> first_record, sibling_record, other_record;
    if (!alice->prepare_directory(Kind::ClipboardStaging, a_observer, first_record, &error) ||
        !alice->prepare_directory(Kind::ClipboardStaging, sibling_observer, sibling_record, &error) ||
        !bob->prepare_directory(Kind::FileReceive, b_observer, other_record, &error)) { check(false, "independent actual directory records allocate"); return; }
    auto entered = std::make_shared<std::atomic<bool>>(false), release = std::make_shared<std::atomic<bool>>(false);
    auto deletes = std::make_shared<std::atomic<unsigned>>(0);
    auto first = create_observed_directory(parent, std::move(a_observer), &error, [entered, release, deletes](const auto& i) -> std::optional<DirectoryResult> {
        if (i.api == DirectoryApi::Delete) {
            ++*deletes; entered->store(true);
            while (!release->load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return {};
    });
    auto sibling = create_observed_directory(parent, std::move(sibling_observer), &error);
    auto foreign_context = create_observed_directory(parent, std::move(b_observer), &error);
    check(first && first->ready() && sibling && sibling->ready() && foreign_context && foreign_context->ready() &&
        alice->accept_directory(first_record, first, &error) && alice->accept_directory(sibling_record, sibling, &error) &&
        bob->accept_directory(other_record, foreign_context, &error) && first_record->resource_id() != sibling_record->resource_id() &&
        first_record->object_id() != sibling_record->object_id(), "each actual directory retains its original backend, nonce and separate resource ID");
    check(alice->observe_cleanup(input(), transport()).ok() && bob->observe_cleanup(input(), transport()).ok(), "directory cleanup begins after original QUIC barriers");
    const bool independent = wait_wallpaper([&] { return entered->load() && sibling_record->verified() && bob->verified(); });
    check(independent && !alice->verified() && !first_record->verified(),
        "one in-flight original directory neither blocks its sibling or Bob nor borrows their successful cleanup");
    first.reset(); sibling.reset(); foreign_context.reset(); alice.reset(); a_result.owner.reset();
    release->store(true);
    // Bob's resource proof becomes visible before the coordinator's separate
    // retained-owner pruning. Wait for both independently observed outcomes.
    check(wait_wallpaper([&] { return first_record->verified() && coordinator.retained() == 1; }) && deletes->load() == 1,
        "departing original owner finishes exactly one delete while its staging publication barrier remains pending");
    const auto sessions = f.journal->sessions(); const auto session = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == f.context; });
    bool stage_pending = false;
    if (session != sessions.end()) for (const auto& r : session->resources)
        if (r.id == 20) stage_pending = r.disposition == ControlCleanupDisposition::Retiring;
    check(stage_pending, "verified empty roots do not replace the actual staging worker and publication proof");
    scope_ready->store(true);
    check(wait_wallpaper([&] { return coordinator.retained() == 0; }), "original staging scope completes only after both child proof and original worker proof");
    const auto final = f.journal->sessions(); const auto completed = std::find_if(final.begin(), final.end(), [&](const auto& s) { return s.context == f.context; });
    bool typed = false; const std::vector<uint8_t> prefix{'C', 'D', 'T', '1', static_cast<uint8_t>(Kind::ClipboardStaging)};
    if (completed != final.end()) for (const auto& r : completed->resources)
        if (r.id == 20) typed = r.retirement_evidence.size() > 13 && std::equal(prefix.begin(), prefix.end(), r.retirement_evidence.begin()) && r.retirement_evidence[5] == 2;
    check(completed != final.end() && completed->verified() && typed, "terminal scope evidence binds both original directory children and the original aggregate barrier");
}
class ForeignDirectory final : public IObservedDirectory {
public:
    const std::wstring& path() const override { static const std::wstring empty; return empty; }
    bool ready() const override { return false; }
    void close_admission() override {}
    DirectoryCleanupStatus cleanup() override { return status(); }
    DirectoryCleanupStatus status() const override { return {}; }
};
void test_directory_factory_and_retirement() {
    for (unsigned mode = 0; mode != 3; ++mode) {
        Fixture f; if (!f.journal) { check(false, "directory factory admission store opens"); return; }
        const auto parent = f.base / "resources"; std::filesystem::create_directory(parent);
        ControlCleanupCoordinator coordinator(f.journal); auto result = coordinator.prepare(f.context, false); auto admission = owner(result);
        if (!admission || !admission->begin_application().ok()) { check(false, "directory factory application begins"); return; }
        attach_all(admission, std::make_shared<std::atomic<bool>>(true));
        DirectoryObserver observer; std::shared_ptr<ControlCleanupDirectoryJournal> record; std::string error;
        if (!admission->prepare_directory(Kind::ClipboardStaging, observer, record, &error)) { check(false, "directory factory allocates"); return; }
        std::shared_ptr<IObservedDirectory> original;
        if (mode == 0) {
            admission->begin_cleanup(); unsigned calls = 0;
            original = create_observed_directory(parent, std::move(observer), &error, [&](const auto&) -> std::optional<DirectoryResult> { ++calls; return {}; });
            check(original && !original->ready() && !error.empty() && calls == 0,
                "retirement before the directory factory refuses retention before every namespace API");
            admission->observe_cleanup(input(), transport());
            check(wait_wallpaper([&] { return admission->verified(); }) && record->verified(), "retired unused directory factory settles only its unused original allocation");
        } else {
            if (mode == 2) {
                original = create_observed_directory(parent, std::move(observer), &error);
                check(original && original->ready() && admission->accept_directory(record, original, &error), "directory factory accepts only the retained actual backend");
            }
            check(!admission->accept_directory(record, std::make_shared<ForeignDirectory>(), &error) && !error.empty(),
                "an empty-looking foreign directory cannot replace the original factory owner");
            admission->observe_cleanup(input(), transport());
            check(wait_wallpaper([&] { return record->verified(); }) && !admission->verified(),
                "original directory cleanup remains possible while its factory identity violation keeps the scope pending");
        }
    }
}
}
int main() {
    std::cout << std::unitbuf;
    test_aborted_handshake(); test_recovery_status_is_read_only(); test_preparation_publication_failures(); test_application_start_failure();
    test_uncertain_input_retirement(); test_retained_backend_proofs(); test_old_owner_is_not_adopted();
    test_typed_power_cannot_use_scope_proof(); test_typed_power_preparation_and_retirement_race();
    test_typed_power_factory_identity(); test_power_contexts_are_independent();
    test_typed_block_retains_original_thread(); test_block_retirement_before_factory();
    test_power_and_block_children_are_independent();
    test_directory_runners_and_scope_barrier(); test_directory_factory_and_retirement();
    test_wallpaper_shared_original_contexts();
    test_wallpaper_membership_retention_acknowledgment();
    test_wallpaper_retirement_before_counter(); test_wallpaper_factory_identity(); test_wallpaper_cannot_adopt_runtime();
    for (const bool intent : {false, true}) for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published})
        test_wallpaper_membership_preparation_failure(intent, point);
    for (const bool release : {false, true}) for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published})
        test_wallpaper_lease_result_failure(release, point);
    return failures ? 1 : 0;
}
