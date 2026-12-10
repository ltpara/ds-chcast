#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include "chast/control_cleanup_receive_recovery.h"
#include "chast/control_cleanup_receive_verification.h"
#include "chast/control_cleanup_receive_resume.h"
#include "chast/control_cleanup_receive_resume_history.h"
#include "chast/control_cleanup_recovery_lineage.h"
#include "chast/control_cleanup_adjudication.h"
#include "chast/control_cleanup_power.h"
#include "chast/control_cleanup_block_input.h"
#include "chast/control_cleanup_wallpaper.h"
#include "chast/control_cleanup_barrier.h"
#include "chast/control_cleanup_file_adjudication.h"
#include "chast/control_cleanup_file_tree_recovery.h"
#include "chast/control_cleanup_file_source_recovery.h"
#include "chast/host_security.h"
#include "chast/security.h"
#include "chast/host_server.h"
#include "host_media_stub.h"
#include "clipboard_stub.h"
#include "control_cleanup_receive_fixture.h"
#include "access_ticket_vector.h"
#include "../src/host/file_send_source.h"
#include <openssl/sha.h>
#include <set>
#include <stdexcept>
#include <type_traits>

namespace {
using namespace chast;
using Bytes = std::vector<uint8_t>;
using Outcome = ControlCleanupProducerExit::Outcome;
int failures = 0;
void check(bool value, const char* message) { std::printf("%s %s\n", value ? "PASS" : "FAIL", message); if (!value) ++failures; }
bool rename_fixture(const std::filesystem::path& source, const std::filesystem::path& destination) {
    std::error_code error;
    std::filesystem::rename(source, destination, error);
    if (error) std::fprintf(stderr, "fixture rename failed: %s\n", error.message().c_str());
    return !error;
}
int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
constexpr uint32_t permissions = kPermissionFileTransfer | kPermissionClipboard;
const std::string payload = "actual departed producer checkpoint body";
static_assert(!std::is_default_constructible_v<ControlCleanupProducerExit>);
static_assert(!std::is_copy_constructible_v<ControlCleanupProducerExit>);
static_assert(!std::is_default_constructible_v<ControlCleanupReceiveRecoveryGrant>);
static_assert(!std::is_copy_constructible_v<ControlCleanupReceiveRecoveryGrant>);
static_assert(!std::is_default_constructible_v<ControlCleanupReceiveResumeGrant>);
static_assert(!std::is_copy_constructible_v<ControlCleanupReceiveResumeGrant>);
static_assert(!std::is_default_constructible_v<ControlCleanupReceiveResumeClaim>);
static_assert(!std::is_default_constructible_v<IResumedFileReceive>);
static_assert(!std::is_copy_constructible_v<IResumedFileReceive>);
struct Process {
    PROCESS_INFORMATION value{};
    ~Process() {
        if (value.hProcess) { if (WaitForSingleObject(value.hProcess, 0) == WAIT_TIMEOUT) { TerminateProcess(value.hProcess, 99); WaitForSingleObject(value.hProcess, 3000); } CloseHandle(value.hProcess); }
        if (value.hThread) CloseHandle(value.hThread);
    }
    bool launch(const std::wstring& arguments) {
        wchar_t executable[32768]{}; const auto length = GetModuleFileNameW(nullptr, executable, std::size(executable));
        if (!length || length >= std::size(executable)) return false;
        auto command = L"\"" + std::wstring(executable) + L"\" " + arguments;
        STARTUPINFOW startup{}; startup.cb = sizeof(startup);
        return CreateProcessW(executable, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &value) != 0;
    }
};
struct Scratch {
    std::filesystem::path base;
    explicit Scratch(std::filesystem::path supplied = {}) : base(supplied.empty() ?
        chast_test::scratch_directory("rr-" + generate_control_cleanup_id()) : std::move(supplied)) {}
    ~Scratch() { if (!base.empty()) { std::error_code error; std::filesystem::remove_all(base, error); } }
};
ControlCleanupContext context_for(const Process& child) {
    ControlCleanupContext c; std::string error; capture_control_cleanup_process(c, &error);
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(child.value.hProcess, &created, &exited, &kernel, &user)) return {};
    c.process_id = child.value.dwProcessId; c.process_created = uint64_t(created.dwHighDateTime) << 32 | created.dwLowDateTime;
    return c;
}
void exit_observations() {
    std::string error; ControlCleanupContext current; capture_control_cleanup_process(current, &error);
    check(!ControlCleanupProducerExit::observe(current, &error) && !error.empty(), "the actual current producer cannot claim its own exit");
    auto reused = current; --reused.process_created;
    auto reuse = ControlCleanupProducerExit::observe(reused, &error);
    check(reuse && reuse->outcome() == Outcome::PidReused && reuse->matches(reused) && !reuse->matches(current),
        "a real currently occupied PID with a different recorded creation is preserved as PID-reuse evidence, never adopted as the old process");
    auto missing = current; missing.process_id = UINT32_MAX;
    auto absent = ControlCleanupProducerExit::observe(missing, &error);
    check(absent && absent->outcome() == Outcome::Absent && absent->matches(missing), "native STATUS_INVALID_CID proves an absent original PID without treating access denial as termination");
    Process child; if (!child.launch(L"--alive")) { check(false, "own live child starts"); return; }
    const auto actual = context_for(child);
    check(actual.process_created && !ControlCleanupProducerExit::observe(actual, &error) && !error.empty(),
        "zero-time observation refuses an actual live original child without killing it or waiting for departure");
    TerminateProcess(child.value.hProcess, 0); const auto waited = WaitForSingleObject(child.value.hProcess, 3000);
    auto exited = waited == WAIT_OBJECT_0 ? ControlCleanupProducerExit::observe(actual, &error) : nullptr;
    check(exited && exited->matches(actual) && exited->observer().process_id == GetCurrentProcessId() && !exited->evidence().empty(),
        "actual own child termination produces immutable exact-context evidence retained by the new process");
    auto foreign = actual; foreign.store.owner_sid = "S-1-5-18";
    check(!exited->matches(foreign) && !ControlCleanupProducerExit::observe(foreign, &error), "another owner SID cannot substitute for the original producer identity");
}
bool produce(const std::filesystem::path& base, ControlCleanupStoreIdentity identity = {}) {
    chast_test_receive::Fixture f({}, base, std::move(identity)); auto r = f.receive(payload, 77, {}, {}, {}, true, true);
    FileReceiveCheckpoint checkpoint; std::string error;
    if (!r->receiver || !r->receiver->write(reinterpret_cast<const uint8_t*>(payload.data()), 13, &error) || !r->receiver->checkpoint(checkpoint, &error)) return false;
    ExitProcess(0);
}
struct Policy {
    ControlPolicy value;
    std::filesystem::path path;
    explicit Policy(std::filesystem::path p, const ControlCleanupContext& c) : path(std::move(p)) {
        value.issuer = "chast.example"; value.key_id = "kid-test"; value.host_id = c.store.host_id; value.serial = 17; value.issued_at = now;
        ControlPolicyScope alice; alice.subject = "alice"; alice.revision.fill(9); alice.permission_ceiling = permissions; value.scopes.push_back(alice);
    }
    void write() {
        const auto signed_policy = ticket_test::sign_control_policy(ticket_test::sequential_seed(0), value);
        for (const auto& name : {path, std::filesystem::path(path.string() + ".control-policy")}) {
            std::ofstream out(name, std::ios::binary | std::ios::trunc);
            out << "{\"managed\":true,\"mode\":\"restricted\",\"policy_version\":2,\"permission_ceiling\":" << kPermissionAll
                << ",\"control_policy\":\"" << encode_ticket_base64url(signed_policy) << "\"}";
        }
    }
};
struct Hello {
    ClientHello value;
    HostSecurity::TicketRequest ticket;
};
Hello hello(const ControlCleanupReceiveRecoveryRequest& r, const std::string& id, uint32_t mask = permissions, const std::string& subject = "alice", bool legacy = false, bool uppercase = false) {
    AccessTicket t; t.issuer = "chast.example"; t.audience = "device:" + r.owner.store.host_id; t.key_id = "kid-test"; t.host_id = r.owner.store.host_id;
    t.host_public_key_fingerprint = r.owner.store.host_fingerprint; t.subject = subject; t.permissions = mask; t.policy_version = 2;
    if (uppercase) for (auto& c : t.host_public_key_fingerprint) if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
    if (!legacy) t.control_role_revision = r.owner.revision;
    t.issued_at = t.not_before = now; t.expires_at = now + 60; t.id = id; Bytes key;
    ticket_test::ed25519_public_key(ticket_test::sequential_seed(0x80), &key); std::copy(key.begin(), key.end(), t.client_public_key.begin());
    Hello h; h.value.mode = SessionMode::Desktop; h.value.password = "recovery-password"; h.value.requested_permissions = permissions; h.value.nonce.fill(7);
    h.ticket.host_nonce.fill(4); h.ticket.signed_ticket = ticket_test::sign_ticket(ticket_test::sequential_seed(0), ticket_test::encode(t));
    const Bytes nonce(h.value.nonce.begin(), h.value.nonce.end());
    const auto message = access_ticket_proof_message(t.host_id, t.host_public_key_fingerprint, h.ticket.host_nonce, nonce, h.ticket.signed_ticket);
    ticket_test::ed25519_sign(ticket_test::sequential_seed(0x80), message, &h.ticket.proof); return h;
}
void recovery_grants() {
    Scratch scratch; if (scratch.base.empty()) { check(false, "recovery scratch directory exists"); return; }
    const auto child_base = scratch.base / "producer"; Process child;
    if (!child.launch(L"--produce \"" + child_base.wstring() + L"\"")) { check(false, "actual checkpoint producer starts"); return; }
    const auto expected_child = context_for(child); const auto waited = WaitForSingleObject(child.value.hProcess, 15000); DWORD code = 99; GetExitCodeProcess(child.value.hProcess, &code);
    if (waited != WAIT_OBJECT_0 || code) { check(false, "original child checkpoint producer exits normally after its durable Flush"); return; }
    ControlCleanupContext actual; std::string error; capture_control_cleanup_process(actual, &error);
    actual.store.host_id = "observed-receiver-fixture"; actual.store.host_fingerprint = std::string(64, 'a');
    std::shared_ptr<ControlCleanupJournal> journal = ControlCleanupJournal::open((child_base / "journal").wstring(), actual.store, &error);
    if (!journal) { std::printf("open: %s\n", error.c_str()); check(false, "new process reopens original protected journal"); return; }
    const auto original = journal->sessions()[0]; uint64_t receiver = 0;
    for (const auto& resource : original.resources) if (resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CRP2")) receiver = resource.id;
    ControlCleanupReceiveRecoveryRequest request; request.journal = journal;
    request.history = ControlCleanupReceiveHistory::read(journal, original.context.session_id, receiver, 0, &error);
    request.exited = ControlCleanupProducerExit::observe(original.context, &error);
    request.owner = actual; request.owner.runtime_id = generate_control_cleanup_id(); request.owner.session_id = generate_control_cleanup_id();
    request.owner.connection_id = 9; request.owner.subject = "alice"; request.owner.revision.fill(9); request.owner.policy_serial = 17;
    if (!request.history || !request.exited) { std::printf("history: %s\n", error.c_str()); check(false, "actual departed checkpoint evidence reconstructs"); return; }
    request.offer = request.history->checkpoint().binding.offer; request.offer.generation = generate_control_cleanup_id(); request.offer.transfer_id = 99;
    check(original.context.process_id == expected_child.process_id && original.context.process_created == expected_child.process_created &&
        request.history->original_data_open() && request.history->checkpoint().offset == 13 && request.exited->matches(original.context),
        "new process reconstructs the actual departed original body's open prefix, exact creation and required sidecar");
    Policy policy(scratch.base / "policy.json", actual); policy.write();
    HostSecurity::Config config; config.mode = HostAuthMode::Password; config.password_hash = hash_password("recovery-password");
    config.default_permissions = permissions; config.device_id = actual.store.host_id; config.host_fingerprint = actual.store.host_fingerprint;
    config.policy_state = policy.path.string(); config.access_issuer = policy.value.issuer; config.access_kid = policy.value.key_id;
    Bytes issuer_key; ticket_test::ed25519_public_key(ticket_test::sequential_seed(0), &issuer_key); config.access_public_key = encode_ticket_base64url(issuer_key);
    HostSecurity security(config); auto fresh = hello(request, "recovery-original");
    const auto before = journal->head(); auto grant = security.authorize_receive_recovery(request, fresh.value, "127.0.0.1:45000", now, &fresh.ticket, &error);
    if (!grant) { std::printf("grant: %s\n", error.c_str()); check(false, "fresh verified v2 recovery grant mints"); return; }
    check(grant->owner() == request.owner && grant->offer() == request.offer && grant->ticket_id() == "recovery-original" && grant->expires_at() == now + 60 &&
        security.receive_recovery_current(*grant, now, &error) && journal->head() == before && !grant->evidence().empty(),
        "real ticket signature and possession/local authentication mint a sealed current new-owner verification grant without journal or file mutation");
    HostSecurity foreign(config);
    check(!foreign.receive_recovery_current(*grant, now, &error) && !security.receive_recovery_current(*grant, now + 60, &error),
        "another identical security instance and the exact ticket expiry cannot adopt the grant");
    check(!security.authorize_receive_recovery(request, fresh.value, "127.0.0.1:45001", now, &fresh.ticket, &error), "the consumed recovery ticket cannot mint another owner grant");
    HostSecurity configurable(config); auto reconfigured = hello(request, "recovery-config-replaced");
    auto config_grant = configurable.authorize_receive_recovery(request, reconfigured.value, "127.0.0.1:45001", now, &reconfigured.ticket, &error);
    configurable.set_config(config);
    check(config_grant && !configurable.receive_recovery_current(*config_grant, now, &error), "replacing the actual security configuration invalidates its previously minted authority seal");
    for (unsigned field = 0; field < 8; ++field) {
        auto changed = request; auto attempt = hello(request, "invalid-recovery-" + std::to_string(field));
        if (field == 0) changed.owner.subject = "bob";
        if (field == 1) ++changed.owner.process_created;
        if (field == 2) changed.offer.digest[0] ^= 1;
        if (field == 3) changed.offer.generation = request.history->checkpoint().binding.offer.generation;
        if (field == 4) changed.owner.runtime_id = original.context.runtime_id;
        if (field == 5) changed.owner.revision.fill(8);
        if (field == 6) ++changed.owner.policy_serial;
        if (field == 7) attempt.ticket.proof[0] ^= 1;
        check(!security.authorize_receive_recovery(changed, attempt.value, "127.0.0.1:45002", now, &attempt.ticket, &error) && !error.empty(),
            "changed account/process/offer/generation/runtime/revision/serial or possession proof cannot mint a recovery grant");
    }
    auto legacy = hello(request, "recovery-v1", permissions, "alice", true);
    auto no_clipboard = hello(request, "recovery-no-clipboard", kPermissionFileTransfer);
    auto no_file = hello(request, "recovery-no-file", kPermissionClipboard);
    check(!security.authorize_receive_recovery(request, legacy.value, "127.0.0.1:45003", now, &legacy.ticket, &error) &&
        !security.authorize_receive_recovery(request, no_clipboard.value, "127.0.0.1:45003", now, &no_clipboard.ticket, &error) &&
        !security.authorize_receive_recovery(request, no_file.value, "127.0.0.1:45003", now, &no_file.ticket, &error),
        "legacy and partial-capability tickets cannot authorize recovery of the original clipboard file tree");
    auto clicked_config = config; clicked_config.mode = HostAuthMode::Click; HostSecurity clicked(clicked_config); auto click = hello(request, "recovery-approval");
    check(!clicked.authorize_receive_recovery(request, click.value, "127.0.0.1:45004", now, &click.ticket, &error),
        "RequireApproval is not treated as an unattended recovery authorization");
    security.set_default_permissions(kPermissionFileTransfer);
    check(!security.receive_recovery_current(*grant, now, &error), "local capability narrowing invalidates recovery verification before any native read");
    security.set_default_permissions(permissions);
    ++policy.value.serial; ControlPolicyScope bob; bob.subject = "bob"; bob.revision.fill(12); bob.permission_ceiling = permissions; policy.value.scopes.push_back(bob); policy.write();
    check(security.receive_recovery_current(*grant, now, &error), "another account's serial advance preserves the exact original subject's current grant");
    ++policy.value.serial; policy.value.scopes[0].revision.fill(10); policy.write();
    check(!security.receive_recovery_current(*grant, now, &error) && journal->head() == before,
        "actual signed original-subject revision change invalidates the grant without mutating or retiring the old cleanup obligations");
    check(original.outstanding() && !original.verified() && !ControlCleanupCoordinator(journal).prepare(request.owner, false).error.ok(),
        "a verification grant never clears the departed producer's obligations or bypasses ordinary admission");
}
struct RecoveryFixture {
    Scratch scratch;
    Process child;
    ControlCleanupReceiveRecoveryRequest request;
    std::shared_ptr<HostSecurity> security;
    std::unique_ptr<Policy> policy;
    std::string error;
    explicit RecoveryFixture(std::filesystem::path base = {}) : scratch(std::move(base)) {}
    bool ready(ControlCleanupJournalOptions options = {}, ControlCleanupStoreIdentity identity = {}) {
        const auto base = scratch.base / "producer";
        const auto arguments = identity.host_id.empty() ? L"--produce \"" + base.wstring() + L"\"" :
            L"--produce-host \"" + base.wstring() + L"\" \"" + std::filesystem::path(identity.host_id).wstring() + L"\" \"" + std::filesystem::path(identity.host_fingerprint).wstring() + L"\"";
        if (scratch.base.empty() || !child.launch(arguments) || WaitForSingleObject(child.value.hProcess, 15000) != WAIT_OBJECT_0) return false;
        DWORD code = 99; if (!GetExitCodeProcess(child.value.hProcess, &code) || code) return false;
        capture_control_cleanup_process(request.owner, &error);
        request.owner.store.host_id = identity.host_id.empty() ? "observed-receiver-fixture" : identity.host_id;
        request.owner.store.host_fingerprint = identity.host_fingerprint.empty() ? std::string(64, 'a') : identity.host_fingerprint;
        request.journal = ControlCleanupJournal::open((base / "journal").wstring(), request.owner.store, &error, std::move(options)); if (!request.journal) return false;
        const auto sessions = request.journal->sessions(); if (sessions.size() != 1) return false; const auto& original = sessions.front();
        uint64_t receiver = 0; for (const auto& r : original.resources) if (r.prepared.size() >= 4 && std::equal(r.prepared.begin(), r.prepared.begin() + 4, "CRP2")) receiver = r.id;
        request.history = ControlCleanupReceiveHistory::read(request.journal, original.context.session_id, receiver, 0, &error);
        request.exited = ControlCleanupProducerExit::observe(original.context, &error); if (!request.history || !request.exited) return false;
        request.owner.runtime_id = generate_control_cleanup_id(); request.owner.session_id = generate_control_cleanup_id(); request.owner.connection_id = 99;
        request.owner.subject = "alice"; request.owner.revision.fill(9); request.owner.policy_serial = 17;
        request.offer = request.history->checkpoint().binding.offer; request.offer.transfer_id = 99; request.offer.generation = generate_control_cleanup_id();
        policy = std::make_unique<Policy>(scratch.base / "policy.json", request.owner); policy->write();
        HostSecurity::Config cfg; cfg.mode = HostAuthMode::Password; cfg.password_hash = hash_password("recovery-password"); cfg.default_permissions = permissions;
        cfg.device_id = request.owner.store.host_id; cfg.host_fingerprint = request.owner.store.host_fingerprint; cfg.policy_state = policy->path.string();
        cfg.access_issuer = policy->value.issuer; cfg.access_kid = policy->value.key_id; Bytes key; ticket_test::ed25519_public_key(ticket_test::sequential_seed(0), &key);
        cfg.access_public_key = encode_ticket_base64url(key); security = std::make_shared<HostSecurity>(cfg); return true;
    }
    std::shared_ptr<const ControlCleanupReceiveRecoveryGrant> grant(const std::string& id, const ControlCleanupReceiveRecoveryRequest* different = nullptr) {
        const auto& r = different ? *different : request; auto h = hello(r, id);
        return security->authorize_receive_recovery(r, h.value, "127.0.0.1:46000", now, &h.ticket, &error);
    }
    std::shared_ptr<ControlCleanupReceiveRecoveryClaim> claim(const std::string& id) {
        const auto g = grant(id); return request.journal->claim_receive_recovery(*security, g, now, &error);
    }
};
void recovery_claims() {
    RecoveryFixture f; if (!f.ready()) { std::printf("fixture: %s\n", f.error.c_str()); check(false, "claim fixture reconstructs actual child"); return; }
    auto second = f.request; second.owner.session_id = generate_control_cleanup_id(); second.owner.runtime_id = generate_control_cleanup_id(); second.offer.generation = generate_control_cleanup_id();
    auto first = f.grant("claim-first"), other = f.grant("claim-second", &second);
    const auto before = f.request.journal->sequence();
    std::shared_ptr<ControlCleanupReceiveRecoveryClaim> a, b; std::string ea, eb;
    std::thread ta([&] { a = f.request.journal->claim_receive_recovery(*f.security, first, now, &ea); });
    std::thread tb([&] { b = f.request.journal->claim_receive_recovery(*f.security, other, now, &eb); }); ta.join(); tb.join();
    auto claim = a ? a : b;
    check(bool(a) != bool(b) && f.request.journal->sequence() == before + 1 && claim && claim->current(*f.security, now, &f.error),
        "two actual new-process requests race through the original writer and exactly one atomic durable claim wins");
    if (!claim) return;
    check(!f.security->receive_recovery_current(*first, now, &f.error) && !f.request.journal->claim_receive_recovery(*f.security, other, now, &f.error),
        "the pre-claim grant and another claimant cannot bypass the confirmed original transaction fence");
    const auto original = claim->history().context().session_id;
    check(!f.request.journal->retire(original, claim->history().checkpoint().binding.file_resource, &f.error) && claim->current(*f.security, now, &f.error),
        "ordinary old-owner mutations cannot retire a fenced original body");
    auto verification = ControlCleanupReceiveVerification::allocate(claim, f.security, [] { return now; }, &f.error);
    if (!verification) { std::printf("allocate: %s\n", f.error.c_str()); check(false, "claimed verifier allocates"); return; }
    check(!ControlCleanupReceiveVerification::allocate(claim, f.security, [] { return now; }, &f.error), "one durable claim cannot mint two independent original hash/file verification owners");
    const bool verified = verification->run(&f.error); if (!verified) std::printf("verify: %s\n", f.error.c_str());
    check(verified && verification->verified() && verification->observed_length() == 13 && !verification->evidence().empty(),
        "actual read-only new handles verify original parent/file identity, exact CRM1 bytes and only the acknowledged SHA-256 prefix");
    check(verification->cleanup(&f.error) && verification->cleaned(), "the new verifier independently clears its actual hash and closes all native files/anchors with durable cleanup");
    const auto sessions = f.request.journal->sessions(); const auto old = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context.session_id == original; });
    const auto renewed = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == claim->owner(); });
    check(old != sessions.end() && old->outstanding() && !old->verified() && renewed != sessions.end() && renewed->verified() &&
        !ControlCleanupCoordinator(f.request.journal).prepare(f.request.owner, false).error.ok(),
        "verifier cleanup settles only new read/hash owners; original body/tree obligations and ordinary admission remain blocked");
}
void claim_publication_faults() {
    for (const auto point : {ControlCleanupWritePoint::Staged, ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Flushed, ControlCleanupWritePoint::Published}) {
        bool armed = false; ControlCleanupJournalOptions options; options.write_checkpoint = [&](auto actual) { if (armed && actual == point) { armed = false; return false; } return true; };
        RecoveryFixture f; if (!f.ready(options)) { check(false, "fault claim fixture reconstructs"); continue; }
        auto grant = f.grant("fault-claim"); const auto before = f.request.journal->sequence(); armed = true;
        const auto failed = f.request.journal->claim_receive_recovery(*f.security, grant, now, &f.error);
        check(!failed && f.request.journal->sequence() == before && !f.error.empty(), "a failed claim publication returns no native-work authority");
        if (point != ControlCleanupWritePoint::Published) {
            auto retried = f.request.journal->claim_receive_recovery(*f.security, grant, now, &f.error);
            check(retried && retried->current(*f.security, now, &f.error), "an unpublished staged claim safely retries the same immutable grant at the unchanged original chain point");
        } else {
            check(f.request.journal->requires_reopen() && f.request.journal->reconcile(&f.error), "lost claim confirmation preserves the published frame and replays under the original lock");
            check(!f.request.journal->claim_receive_recovery(*f.security, grant, now, &f.error), "reconciled unacknowledged claim remains fenced and cannot mint replacement native authority");
            auto refreshed = f.request; refreshed.history = ControlCleanupReceiveHistory::read(f.request.journal, f.request.history->context().session_id,
                f.request.history->checkpoint().binding.resource, 0, &f.error);
            check(refreshed.history && !refreshed.history->recovery_session().empty() && !f.grant("replacement-fault-claim", &refreshed),
                "a freshly read original checkpoint still exposes its permanent claim and refuses a second recovery ticket");
            grant.reset(); refreshed.journal.reset(); f.request.journal.reset();
            f.request.journal = ControlCleanupJournal::open((f.scratch.base / "producer" / "journal").wstring(), f.request.owner.store, &f.error);
            f.request.history = f.request.journal ? ControlCleanupReceiveHistory::read(f.request.journal, refreshed.history->context().session_id,
                refreshed.history->checkpoint().binding.resource, 0, &f.error) : nullptr;
            check(f.request.history && !f.request.history->recovery_session().empty() && !f.grant("reopened-fault-claim"),
                "a fresh writer replays the exact durable claim fence and cannot adopt the lost original owner's in-memory seal");
        }
    }
}
void actual_file_verification() {
    for (unsigned change = 0; change < 8; ++change) {
        RecoveryFixture f; if (!f.ready()) { check(false, "actual verification fixture reconstructs"); continue; }
        auto claim = f.claim("file-change-" + std::to_string(change)); if (!claim) { check(false, "actual verification claim commits"); continue; }
        const auto& h = claim->history(); const auto body = std::filesystem::path(h.payload_parent()) / h.payload_leaf();
        const auto metadata = std::filesystem::path(h.sidecar_parent()) / h.sidecar_leaf();
        if (change == 0 || change == 1) { std::fstream out(change ? metadata : body, std::ios::in | std::ios::out | std::ios::binary); out.put('X'); }
        if (change == 2) std::filesystem::resize_file(body, 12);
        if (change == 3) {
            if (!rename_fixture(body, body.wstring() + L".original")) {
                check(false, "actual payload replacement fixture renames the original file");
                continue;
            }
            std::ofstream out(body, std::ios::binary);
            out << payload.substr(0, 13);
        }
        if (change == 4 && !CreateHardLinkW((body.wstring() + L".other").c_str(), body.c_str(), nullptr)) { check(false, "own body hardlink fixture creates"); continue; }
        if (change == 5) { std::ofstream out(body, std::ios::binary | std::ios::app); out << "tail"; }
        if (change == 6) { const auto parent = body.parent_path();
            if (!rename_fixture(parent, parent.wstring() + L".original")) { check(false, "actual payload parent replacement fixture renames the original directory"); continue; }
            std::filesystem::create_directory(parent); std::ofstream out(body, std::ios::binary); out << payload.substr(0, 13); }
        if (change == 7 && !rename_fixture(metadata, metadata.wstring() + L".missing")) { check(false, "missing sidecar fixture renames the original metadata"); continue; }
        DWORD handles_before = 0, handles_after = 0; GetProcessHandleCount(GetCurrentProcess(), &handles_before);
        auto verifier = ControlCleanupReceiveVerification::allocate(claim, f.security, [] { return now; }, &f.error);
        if (!verifier) { check(false, "file-change verifier allocates"); continue; }
        const bool result = verifier->run(&f.error);
        check(change == 5 ? result && verifier->observed_length() == 17 : !result && !verifier->verified() && verifier->evidence().empty(),
            "changed real prefix/CRM1/length/file/links/parent or missing sidecar refuses; an unacknowledged suffix is only observed, never accepted as checkpoint data");
        const bool cleaned = verifier->cleanup(&f.error); GetProcessHandleCount(GetCurrentProcess(), &handles_after);
        if (!cleaned) std::printf("file cleanup %u: %s\n", change, f.error.c_str());
        check(cleaned && verifier->cleaned() && handles_before == handles_after, "failed/successful actual verification closes every independently owned handle without modifying original data or requiring current read permission");
        if (change == 5) check(std::filesystem::file_size(body) == 17, "read-only prefix verification preserves the unacknowledged suffix for a later independently authorized truncation");
    }
}
void verification_confirmation_faults() {
    for (const unsigned fault : {15u, 16u, 17u, 18u, 19u, 20u, 22u}) {
        unsigned calls = 0; bool armed = false; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published && ++calls == fault) { armed = false; return false; } return true; };
        RecoveryFixture f; if (!f.ready(options)) { check(false, "confirmation-fault fixture reconstructs"); continue; }
        auto claim = f.claim("verification-confirmation-" + std::to_string(fault)); if (!claim) { check(false, "verification-fault claim commits"); continue; }
        DWORD before = 0, after = 0; GetProcessHandleCount(GetCurrentProcess(), &before);
        auto verifier = ControlCleanupReceiveVerification::allocate(claim, f.security, [] { return now; }, &f.error); if (!verifier) { check(false, "verification-fault owner allocates"); continue; }
        armed = true; const bool result = verifier->run(&f.error);
        check(!result && calls == fault && !verifier->verified() && verifier->evidence().empty(),
            "lost native-read/hash/final-confirmation publication never publishes a usable prefix proof or repeats the original effect");
        const bool cleaned = verifier->cleanup(&f.error); GetProcessHandleCount(GetCurrentProcess(), &after);
        if (!cleaned) std::printf("confirmation cleanup %u: %s\n", fault, f.error.c_str());
        if (before != after) std::printf("confirmation handles %u: before=%lu after=%lu cleaned=%d\n", fault, before, after, cleaned);
        check(cleaned && verifier->cleaned() && before == after, "original returned/not-submitted evidence reconciles the retained new owner and independently closes every actual handle");
    }
    for (const unsigned fault : {3u, 5u, 6u}) {
        unsigned calls = 0; bool armed = false; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published && ++calls == fault) { armed = false; return false; } return true; };
        RecoveryFixture f; if (!f.ready(options)) { check(false, "cleanup-fault fixture reconstructs"); continue; }
        auto claim = f.claim("cleanup-confirmation-" + std::to_string(fault)); if (!claim) { check(false, "cleanup-fault claim commits"); continue; }
        DWORD before = 0, after = 0; GetProcessHandleCount(GetCurrentProcess(), &before);
        auto verifier = ControlCleanupReceiveVerification::allocate(claim, f.security, [] { return now; }, &f.error);
        if (!verifier || !verifier->run(&f.error)) { check(false, "cleanup-fault actual prefix verifies"); continue; }
        armed = true; check(!verifier->cleanup(&f.error) && !verifier->cleaned(), "lost original hash-clear/native-close intent or return does not fabricate completed cleanup");
        std::weak_ptr<ControlCleanupReceiveVerification> retained = verifier; verifier.reset(); auto original = retained.lock();
        check(original && original->cleanup(&f.error) && original->cleaned(), "failed cleanup retains the same actual owner after caller release and retries its own exact evidence");
        GetProcessHandleCount(GetCurrentProcess(), &after); original.reset();
        if (before != after || !retained.expired()) std::printf("cleanup release %u: before=%lu after=%lu expired=%d\n", fault, before, after, retained.expired());
        check(before == after && retained.expired(), "completed original cleanup releases the retained owner and all its actual handles");
    }
}
void verification_authority_expiry() {
    RecoveryFixture f; if (!f.ready()) { check(false, "expired-verification fixture reconstructs"); return; }
    auto claim = f.claim("expired-file-verification"); int64_t clock = now;
    auto verifier = ControlCleanupReceiveVerification::allocate(claim, f.security, [&clock] { return clock; }, &f.error);
    if (!verifier) { check(false, "expiry verifier allocates while authorized"); return; }
    DWORD before = 0, after = 0; GetProcessHandleCount(GetCurrentProcess(), &before); clock += 60;
    check(!verifier->run(&f.error) && verifier->evidence().empty(), "the exact expiry between allocation and native opening refuses all new reads");
    check(verifier->cleanup(&f.error) && verifier->cleaned(), "expired read authority still permits this original new owner's reserved cleanup");
    GetProcessHandleCount(GetCurrentProcess(), &after); check(before == after, "expiry before native opening acquires no file or parent handles");
}
std::shared_ptr<ControlCleanupReceiveVerification> completed_verifier(RecoveryFixture& f) {
    auto claim = f.claim("resume-predecessor");
    auto value = claim ? ControlCleanupReceiveVerification::allocate(claim, f.security, [] { return now; }, &f.error) : nullptr;
    if (!value || !value->run(&f.error) || !value->cleanup(&f.error)) { std::printf("predecessor: %s\n", f.error.c_str()); return {}; }
    return value;
}
ControlCleanupReceiveRecoveryRequest resumed_request(const RecoveryFixture& f) {
    auto r = f.request; r.owner.runtime_id = generate_control_cleanup_id(); r.owner.session_id = generate_control_cleanup_id(); r.owner.connection_id += 1000; return r;
}
std::shared_ptr<const ControlCleanupReceiveResumeGrant> resume_grant(RecoveryFixture& f,
    const std::shared_ptr<ControlCleanupReceiveVerification>& verifier, const ControlCleanupReceiveRecoveryRequest& r, const std::string& id) {
    auto h = hello(r, id); return f.security->authorize_receive_resume(verifier, r.owner, h.value, "127.0.0.1:48000", now, &h.ticket, &f.error);
}
void resumed_file() {
    RecoveryFixture f; if (!f.ready()) { check(false, "resume reconstructs a departed actual producer"); return; }
    const auto body = std::filesystem::path(f.request.history->payload_parent()) / f.request.history->payload_leaf();
    { std::ofstream out(body, std::ios::binary | std::ios::app); out << "tail"; }
    const auto verifier = completed_verifier(f); if (!verifier) { check(false, "resume predecessor independently verifies and cleans"); return; }
    const auto r = resumed_request(f); const auto grant = resume_grant(f, verifier, r, "new-resume-owner");
    const auto claim = f.request.journal->claim_receive_resume(*f.security, grant, now, &f.error);
    if (!claim) { std::printf("resume claim: %s\n", f.error.c_str()); check(false, "resume durable successor claim commits"); return; }
    check(!resume_grant(f, verifier, resumed_request(f), "duplicate-resume-owner"), "a completed verifier cannot mint a second successor after its fence transferred");
    DWORD before = 0, after = 0; GetProcessHandleCount(GetCurrentProcess(), &before);
    auto value = ControlCleanupReceiveResume::allocate(claim, f.security, [] { return now; }, &f.error);
    check(value && !ControlCleanupReceiveResume::allocate(claim, f.security, [] { return now; }, &f.error), "one durable successor retains exactly one new file/hash owner");
    const bool started = value && value->start(&f.error); if (!started) std::printf("resume start: %s\n", f.error.c_str());
    check(started && value->ready() && value->offset() == 13 && std::filesystem::file_size(body) == 13,
        "the same actual writable handle rehashes its prefix, confirms truncate and flush before exposing offset 13");
    if (!started) { if (value) value->cleanup(&f.error); return; }
    check(!value->write(12, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(payload.data()), 1), &f.error) && std::filesystem::file_size(body) == 13,
        "an out-of-order resumed chunk cannot change the original file");
    const auto bytes = std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(payload.data() + 13), payload.size() - 13);
    check(value->write(13, bytes.first(3), &f.error), "resumed native Write and exact returned bytes extend the rebuilt original hash");
    ControlCleanupReceiveResumeCheckpoint checkpoint;
    check(value->checkpoint(checkpoint, &f.error) && checkpoint.offset == 16 && checkpoint.flush_sequence && checkpoint.offer == claim->offer() &&
        checkpoint.file_object != f.request.history->checkpoint().binding.file_object && checkpoint.session == claim->owner().session_id && !checkpoint.evidence.empty(),
        "new checkpoint binds its own actual file/Flush and fresh offer rather than recycling old native evidence");
    check(value->write(16, bytes.subspan(3), &f.error) && value->finish(&f.error) && value->digest_verified() && !value->evidence().empty(),
        "remaining chunks finish only after the freshly rebuilt full SHA-256 matches the immutable original offer");
    const bool cleaned = value->cleanup(&f.error); if (!cleaned) std::printf("resume cleanup: %s\n", f.error.c_str());
    GetProcessHandleCount(GetCurrentProcess(), &after);
    check(cleaned && value->cleaned() && before == after, "resumed owner durably clears its hash and closes each actual file/anchor without deleting original bytes");
    std::ifstream input(body, std::ios::binary); const std::string actual{std::istreambuf_iterator<char>(input), {}};
    check(actual == payload, "the original file contains the exact complete offer after replacing only its unacknowledged tail");
    const auto sessions = f.request.journal->sessions();
    const auto old = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == f.request.history->context(); });
    check(old != sessions.end() && old->outstanding() && !old->ended && std::any_of(old->resources.begin(), old->resources.end(), [&](const auto& resource) {
        return resource.recovery_session == claim->owner().session_id;
    }), "new owner cleanup does not fabricate original tree/resource retirement or publication");
}
void resume_authority_and_changes() {
    for (unsigned change = 0; change != 9; ++change) {
        RecoveryFixture f; if (!f.ready()) { check(false, "resume rejection fixture reconstructs"); continue; }
        const auto verifier = completed_verifier(f); if (!verifier) { check(false, "resume rejection predecessor completes"); continue; }
        auto r = resumed_request(f); auto h = hello(r, "resume-reject-" + std::to_string(change), change == 1 ? kPermissionFileTransfer : permissions);
        if (change == 0) r.owner.process_created++;
        if (change == 2) h.ticket.proof[0] ^= 1;
        if (change < 3) {
            check(!f.security->authorize_receive_resume(verifier, r.owner, h.value, "127.0.0.1:48001", now, &h.ticket, &f.error),
                "resume rejects forged actual owner, missing Clipboard capability and invalid new possession proof"); continue;
        }
        auto grant = resume_grant(f, verifier, r, "resume-change-" + std::to_string(change));
        auto claim = f.request.journal->claim_receive_resume(*f.security, grant, now, &f.error);
        if (!claim) { check(false, "resume change claim commits"); continue; }
        const auto body = std::filesystem::path(f.request.history->payload_parent()) / f.request.history->payload_leaf();
        if (change == 3) { std::fstream out(body, std::ios::binary | std::ios::in | std::ios::out); out << 'X'; }
        if (change == 6) {
            const auto metadata = std::filesystem::path(f.request.history->sidecar_parent()) / f.request.history->sidecar_leaf();
            std::fstream out(metadata, std::ios::binary | std::ios::in | std::ios::out); out << 'X';
        }
        if (change == 7) {
            if (!rename_fixture(body, body.wstring() + L".old")) { check(false, "resume fixture renames the old payload"); continue; }
            std::ofstream out(body, std::ios::binary); out << payload.substr(0, 13);
        }
        if (change == 8 && !CreateHardLinkW((body.wstring() + L".other").c_str(), body.c_str(), nullptr)) { check(false, "resume hardlink fixture creates"); continue; }
        int64_t clock = now;
        auto value = ControlCleanupReceiveResume::allocate(claim, f.security, [&] { return clock; }, &f.error);
        if (change == 4) clock = now + 60;
        if (change == 5) f.security->set_default_permissions(0);
        check(value && !value->start(&f.error) && !value->ready() && value->evidence().empty() && std::filesystem::file_size(body) == 13,
            "changed prefix/CRM1/object/link or expired/revoked capabilities after old verification cannot authorize truncation/write");
        check(value && value->cleanup(&f.error), "failed writable verification cleans only its distinct new handles even after revocation");
    }
}
void concurrent_resume_claims() {
    RecoveryFixture f; if (!f.ready()) { check(false, "parallel resume fixture reconstructs"); return; }
    auto verifier = completed_verifier(f); if (!verifier) { check(false, "parallel resume predecessor completes"); return; }
    const auto a = resumed_request(f), b = resumed_request(f);
    const auto ga = resume_grant(f, verifier, a, "parallel-resume-a"), gb = resume_grant(f, verifier, b, "parallel-resume-b");
    if (!ga || !gb) { check(false, "two independent fresh successor tickets verify at the same chain point"); return; }
    std::shared_ptr<ControlCleanupReceiveResumeClaim> ca, cb; std::string ea, eb;
    std::thread first([&] { ca = f.request.journal->claim_receive_resume(*f.security, ga, now, &ea); });
    std::thread second([&] { cb = f.request.journal->claim_receive_resume(*f.security, gb, now, &eb); }); first.join(); second.join();
    check(bool(ca) != bool(cb), "parallel authorized successor claims atomically yield one durable owner");
    const auto winner = ca ? ca : cb;
    check(winner && winner->current(*f.security, now, &f.error), "the winning successor retains current authority while its old verifier stays ended");
}
void resume_requires_clean_predecessor() {
    RecoveryFixture f; if (!f.ready()) { check(false, "resume predecessor lifetime fixture reconstructs"); return; }
    const auto claim = f.claim("unclean-resume-predecessor");
    auto verifier = claim ? ControlCleanupReceiveVerification::allocate(claim, f.security, [] { return now; }, &f.error) : nullptr;
    if (!verifier || !verifier->run(&f.error)) { check(false, "resume predecessor lifetime verifies"); return; }
    const auto r = resumed_request(f); auto h = hello(r, "clean-predecessor-resume");
    check(!f.security->authorize_receive_resume(verifier, r.owner, h.value, "127.0.0.1:48003", now, &h.ticket, &f.error),
        "a verified prefix whose actual read/hash owners are still open cannot mint writable successor authority");
    check(verifier->cleanup(&f.error) && bool(f.security->authorize_receive_resume(verifier, r.owner, h.value, "127.0.0.1:48003", now, &h.ticket, &f.error)),
        "independent predecessor cleanup/End permits the fresh ticket to authorize a new session");
}
void resumed_effect_faults() {
    for (unsigned phase = 0; phase != 3; ++phase) for (unsigned fault : {1u, 2u, 3u, 4u, 7u, 8u}) {
        if (!phase && fault > 4) continue;
        bool armed = false; unsigned calls = 0; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published && ++calls == fault) { armed = false; return false; } return true; };
        RecoveryFixture f; if (!f.ready(options)) { check(false, "resumed chunk/checkpoint/digest fault fixture reconstructs"); continue; }
        auto verifier = completed_verifier(f); if (!verifier) { check(false, "resumed effect predecessor completes"); continue; }
        auto grant = resume_grant(f, verifier, resumed_request(f), "resumed-effect-fault");
        auto claim = f.request.journal->claim_receive_resume(*f.security, grant, now, &f.error);
        DWORD before = 0, after = 0; GetProcessHandleCount(GetCurrentProcess(), &before);
        auto value = claim ? ControlCleanupReceiveResume::allocate(claim, f.security, [] { return now; }, &f.error) : nullptr;
        if (!value || !value->start(&f.error)) { check(false, "resumed effect owner starts"); if (value) value->cleanup(&f.error); continue; }
        const auto suffix = std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(payload.data() + 13), payload.size() - 13);
        if (phase && !value->write(13, suffix, &f.error)) { check(false, "resumed effect setup writes"); value->cleanup(&f.error); continue; }
        ControlCleanupReceiveResumeCheckpoint checkpoint; checkpoint.offset = UINT64_MAX; armed = true;
        const bool result = !phase ? value->write(13, suffix, &f.error) : phase == 1 ? value->checkpoint(checkpoint, &f.error) : value->finish(&f.error);
        check(!result && calls == fault && !value->ready() && !value->digest_verified() && value->evidence().empty() && checkpoint.offset == UINT64_MAX,
            "lost original Write/hash/Query/Flush/checkpoint/full-digest confirmation publishes no offset or successful transfer evidence");
        const bool cleaned = value->cleanup(&f.error); if (!cleaned) std::printf("effect fault %u/%u cleanup: %s\n", phase, fault, f.error.c_str());
        GetProcessHandleCount(GetCurrentProcess(), &after);
        if (before != after) std::printf("effect handles %u/%u: before=%lu after=%lu cleaned=%d\n", phase, fault, before, after, cleaned);
        check(cleaned && before == after, "uncertain resumed effect closes its own original handles using returned/NotSubmitted evidence without repeating native mutation");
    }
    for (unsigned fault : {2u, 3u, 5u, 6u}) {
        bool armed = false; unsigned calls = 0; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published && ++calls == fault) { armed = false; return false; } return true; };
        RecoveryFixture f; if (!f.ready(options)) { check(false, "resumed cleanup fault fixture reconstructs"); continue; }
        auto verifier = completed_verifier(f); if (!verifier) { check(false, "resumed cleanup predecessor completes"); continue; }
        auto grant = resume_grant(f, verifier, resumed_request(f), "resumed-cleanup-fault"); auto claim = f.request.journal->claim_receive_resume(*f.security, grant, now, &f.error);
        DWORD before = 0, after = 0; GetProcessHandleCount(GetCurrentProcess(), &before);
        auto value = claim ? ControlCleanupReceiveResume::allocate(claim, f.security, [] { return now; }, &f.error) : nullptr;
        if (!value || !value->start(&f.error)) { check(false, "resumed cleanup owner starts"); if (value) value->cleanup(&f.error); continue; }
        armed = true; check(!value->cleanup(&f.error) && !value->cleaned(), "unconfirmed hash clear or native Close retains the exact resumed owner");
        std::weak_ptr<ControlCleanupReceiveResume> retained = value; value.reset(); auto original = retained.lock();
        const bool cleaned = original && original->cleanup(&f.error);
        GetProcessHandleCount(GetCurrentProcess(), &after); original.reset();
        check(cleaned && before == after && retained.expired(), "caller release does not lose pending cleanup; the same owner retries, closes every new handle and releases retention");
    }
}
void resume_claim_faults() {
    for (const auto point : {ControlCleanupWritePoint::Staged, ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Flushed, ControlCleanupWritePoint::Published}) {
        bool armed = false; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto actual) { if (armed && actual == point) { armed = false; return false; } return true; };
        RecoveryFixture f; if (!f.ready(options)) { check(false, "resume claim fault fixture reconstructs"); continue; }
        auto verifier = completed_verifier(f); if (!verifier) { check(false, "resume claim fault predecessor completes"); continue; }
        const auto r = resumed_request(f); auto grant = resume_grant(f, verifier, r, "resume-fault"); armed = true;
        check(!f.request.journal->claim_receive_resume(*f.security, grant, now, &f.error), "lost successor claim confirmation cannot return native write authority");
        if (point != ControlCleanupWritePoint::Published) {
            check(bool(f.request.journal->claim_receive_resume(*f.security, grant, now, &f.error)), "unpublished successor safely retries the exact original sealed grant");
        } else {
            check(f.request.journal->reconcile(&f.error) && !f.request.journal->claim_receive_resume(*f.security, grant, now, &f.error) &&
                !resume_grant(f, verifier, resumed_request(f), "duplicate-lost-resume"), "published successor remains uniquely fenced after reconcile and cannot be reissued");
        }
    }
}
void resume_return_faults() {
    // The start path has two source preparations and 24 confirmed operation
    // frames. These points cover prefix read/hash/proof and truncate/flush.
    for (unsigned fault : {15u, 16u, 20u, 21u, 22u, 23u, 24u, 25u, 26u}) {
        unsigned calls = 0; bool armed = false; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published && ++calls == fault) { armed = false; return false; } return true; };
        RecoveryFixture f; if (!f.ready(options)) { check(false, "resume original-return fault fixture reconstructs"); continue; }
        auto verifier = completed_verifier(f); if (!verifier) { check(false, "resume original-return fault predecessor completes"); continue; }
        const auto r = resumed_request(f); auto grant = resume_grant(f, verifier, r, "resume-return-fault");
        auto claim = f.request.journal->claim_receive_resume(*f.security, grant, now, &f.error);
        DWORD before = 0, after = 0; GetProcessHandleCount(GetCurrentProcess(), &before);
        auto value = claim ? ControlCleanupReceiveResume::allocate(claim, f.security, [] { return now; }, &f.error) : nullptr;
        if (!value) { check(false, "resume fault owner allocates"); continue; }
        armed = true;
        check(!value->start(&f.error) && calls == fault && !value->ready() && value->offset() == 0 && value->evidence().empty(),
            "lost read/hash/prefix/truncate/flush confirmation exposes no writable ready state or checkpoint");
        const bool cleaned = value->cleanup(&f.error); if (!cleaned) std::printf("resume fault cleanup %u: %s\n", fault, f.error.c_str());
        GetProcessHandleCount(GetCurrentProcess(), &after);
        check(cleaned && value->cleaned() && before == after, "same resumed owner reconciles its exact returned/NotSubmitted operation and closes all new handles");
    }
}
#include "control_cleanup_receive_publication_cases.h"
#include "control_cleanup_receive_resume_history_cases.h"
#include "control_cleanup_receive_restart_cases.h"
#include "control_cleanup_receive_host_cases.h"
#include "control_cleanup_recovery_lineage_cases.h"
#include "control_cleanup_adjudication_cases.h"
#include "control_cleanup_file_adjudication_cases.h"
} // namespace
int wmain(int argc, wchar_t** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 2 && std::wstring(argv[1]) == L"--alive") { Sleep(20000); return 0; }
    if (argc == 3 && std::wstring(argv[1]) == L"--produce") return produce(argv[2]) ? 0 : 2;
    if (argc == 4 && std::wstring(argv[1]) == L"--produce-resume-history") return produce_resume_history(argv[2], _wtoi(argv[3])) ? 0 : 2;
    if (argc == 3 && std::wstring(argv[1]) == L"--produce-restarted-checkpoint") return produce_restarted_checkpoint(argv[2]) ? 0 : 2;
    if (argc == 4 && std::wstring(argv[1]) == L"--produce-lineage") return produce_lineage(argv[2], _wtoi(argv[3])) ? 0 : 2;
    if (argc == 4 && std::wstring(argv[1]) == L"--produce-adjudication") return produce_adjudication(argv[2], _wtoi(argv[3])) ? 0 : 2;
    if (argc == 4 && std::wstring(argv[1]) == L"--produce-wallpaper-baseline") return produce_wallpaper_baseline(argv[2], _wtoi(argv[3])) ? 0 : 2;
    if (argc == 4 && std::wstring(argv[1]) == L"--produce-wallpaper-baseline-successor")
        return produce_wallpaper_baseline_successor(argv[2], _wtoi(argv[3])) ? 0 : 2;
    if (argc == 3 && std::wstring(argv[1]) == L"--produce-clean-adjudication-lineage") return produce_clean_adjudication_lineage(argv[2]) ? 0 : 2;
    if (argc == 3 && std::wstring(argv[1]) == L"--produce-unended-verified-adjudication-lineage") return produce_unended_verified_adjudication_lineage(argv[2]) ? 0 : 2;
    if (argc == 4 && std::wstring(argv[1]) == L"--produce-never-submitted-lineage")
        return produce_never_submitted_adjudication_lineage(argv[2], _wtoi(argv[3])) ? 0 : 2;
    if (argc == 3 && std::wstring(argv[1]) == L"--produce-verified-receiver") return produce_adjudication_verified_receiver(argv[2]) ? 0 : 2;
    if (argc == 3 && std::wstring(argv[1]) == L"--produce-open-final-receiver") return produce_adjudication_open_final_receiver(argv[2]) ? 0 : 2;
    if (argc == 3 && std::wstring(argv[1]) == L"--produce-cancelled-receiver") return produce_adjudication_cancelled_receiver(argv[2]) ? 0 : 2;
    if (argc == 3 && std::wstring(argv[1]) == L"--produce-cancelled-receiver-before-terminal") return produce_adjudication_cancelled_receiver_before_terminal(argv[2]) ? 0 : 2;
    if (argc == 3 && std::wstring(argv[1]) == L"--produce-multiple-final-receivers") return produce_adjudication_multiple_final_receivers(argv[2]);
    if (argc == 3 && std::wstring(argv[1]) == L"--produce-complete-multiple-tree") return produce_adjudication_complete_multiple_tree(argv[2]) ? 0 : 2;
    if (argc == 4 && std::wstring(argv[1]) == L"--produce-complete-multiple-tree") return produce_adjudication_complete_multiple_tree(argv[2], _wtoi(argv[3]) != 0) ? 0 : 2;
    if (argc == 3 && std::wstring(argv[1]) == L"--produce-scoped-barriers") return produce_adjudication_scoped_barriers(argv[2]) ? 0 : 2;
    if (argc == 5 && std::wstring(argv[1]) == L"--produce-bad-logical-participant")
        return produce_adjudication_bad_logical_participant(argv[2], static_cast<uint8_t>(_wtoi(argv[3])), _wtoi(argv[4]) != 0) ? 0 : 2;
    if (argc == 4 && std::wstring(argv[1]) == L"--produce-native-file") return produce_native_file(argv[2], _wtoi(argv[3])) ? 0 : 2;
    if (argc == 4 && std::wstring(argv[1]) == L"--produce-native-source") return produce_native_source(argv[2], _wtoi(argv[3])) ? 0 : 2;
    if (argc == 4 && std::wstring(argv[1]) == L"--produce-file-source-successor") return produce_file_source_successor(argv[2], _wtoi(argv[3])) ? 0 : 2;
    if (argc == 5 && std::wstring(argv[1]) == L"--produce-host") {
        const auto host = std::filesystem::path(argv[3]).u8string(), fingerprint = std::filesystem::path(argv[4]).u8string();
        return produce(argv[2], {std::string(host.begin(), host.end()), std::string(fingerprint.begin(), fingerprint.end()), {}}) ? 0 : 2;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--host-resume-tests") {
        WSADATA wsa{}; if (WSAStartup(MAKEWORD(2, 2), &wsa)) return 2;
        resumed_host_flow(); WSACleanup(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--receipt-ack-tests") {
        control_role_receipt_acknowledgement_golden(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--publication-tests") {
        resumed_receiver_publication(); resumed_publication_faults(); resumed_publication_refusals();
        retirement_confirmation_retries(); resumed_intent_cancellation(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--resume-history-tests") {
        resumed_history_processes(); resumed_history_live(); resumed_history_bindings(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--restart-tests") {
        restart_native_flow(); restart_authority_refusals(); restart_claim_faults(); restart_actual_revalidation(); repeated_restart_lineage(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--lineage-tests") {
        lineage_all_resources_and_participants(); lineage_early_unknown_and_lost_claim(); lineage_legacy_binding(); lineage_live_participant(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--adjudication-tests") {
        control_role_receipt_canonical_encoding();
        control_role_receipt_acknowledgement_golden();
        adjudication_authority(); adjudication_claims(); adjudication_finalization(); adjudication_finalization_with_tree_certificates();
        adjudication_worker_coordinator_finalizes_complete_lineage();
        adjudication_receipts_across_policy_change();
        adjudication_never_submitted_and_unknown_effects();
        adjudication_faults_and_stale(); adjudication_departed_successors();
        adjudication_barrier_departed_producer_outcomes(); adjudication_verified_receiver_successor();
        adjudication_multiple_receiver_generations(); adjudication_borrow_terminal_successor_reuse();
        adjudication_logical_predecessor_mismatch(); adjudication_cancelled_receiver_recovery();
        adjudication_scope_replay(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--adjudication-finalization-tests") {
        adjudication_finalization(); adjudication_finalization_with_tree_certificates(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--application-scope-tests") {
        adjudication_never_submitted_and_unknown_effects({11}); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--wallpaper-lease-history-tests") {
        adjudication_never_submitted_and_unknown_effects({12, 13, 14, 15, 16, 17, 18, 19, 20, 21}); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--wallpaper-baseline-tests") {
        wallpaper_baseline_successor_recovery(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--source-history-tests") {
        native_source_reconstruction(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--file-adjudication-tests") {
        native_file_disposition(); native_file_publication(); native_file_refusals(); native_file_confirmation_faults();
        native_file_preservation_and_absence(); native_file_cleanup_and_revocation_faults(); native_directory_disposition(); native_source_reconstruction();
        native_source_successor_recovery();
        native_file_tree_coordinator(); adjudication_barrier_member_scoping(); native_file_tree_successor_worker();
        adjudication_open_receiver_recovery(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--source-successor-tests") {
        native_source_successor_recovery(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--file-tree-tests") {
        native_file_tree_coordinator(); native_file_tree_successor_worker(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::wstring(argv[1]) == L"--resume-tests") {
        resumed_file(); resume_authority_and_changes(); resume_requires_clean_predecessor(); concurrent_resume_claims(); resume_claim_faults(); resume_return_faults(); resumed_effect_faults(); return failures ? 1 : 0;
    }
    exit_observations(); recovery_grants(); recovery_claims(); claim_publication_faults(); actual_file_verification(); verification_confirmation_faults(); verification_authority_expiry(); return failures ? 1 : 0;
}
