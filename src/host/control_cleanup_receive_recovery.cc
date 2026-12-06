#define NOMINMAX
#include "chast/control_cleanup_receive_recovery.h"
#include "chast/control_cleanup_receive_resume.h"
#include <windows.h>
#include "chast/control_cleanup_receive.h"
#include "chast/host_security.h"
#include "chast/host_settings.h"
#include "chast/identity.h"
#include <openssl/sha.h>
#include <algorithm>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
constexpr uint32_t required = kPermissionFileTransfer | kPermissionClipboard;
bool fail(std::string* error, const char* message) { if (error) *error = message; return false; }
bool nonce(const std::string& s) { return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }); }
void number(Bytes& bytes, uint64_t value, unsigned width = 8) { for (unsigned n = 0; n < width; ++n) bytes.push_back(static_cast<uint8_t>(value >> (8 * n))); }
void text(Bytes& bytes, const std::string& s) { number(bytes, s.size(), 2); bytes.insert(bytes.end(), s.begin(), s.end()); }
void hash(Bytes& bytes, const Bytes& value) { std::array<uint8_t, 32> out{}; SHA256(value.data(), value.size(), out.data()); bytes.insert(bytes.end(), out.begin(), out.end()); }
void context(Bytes& b, const ControlCleanupContext& c) {
    text(b, c.store.host_id); text(b, c.store.host_fingerprint); text(b, c.store.owner_sid); text(b, c.runtime_id); text(b, c.session_id);
    number(b, c.connection_id); text(b, c.subject); b.insert(b.end(), c.revision.begin(), c.revision.end()); number(b, c.policy_serial);
    number(b, c.os_session_id, 4); number(b, c.process_id, 4); number(b, c.process_created);
}
bool actual_owner(const ControlCleanupContext& c) {
    HANDLE token = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) { CloseHandle(token); return false; }
    if (GetLastError() != ERROR_NO_TOKEN) return false;
    ControlCleanupContext actual; std::string error;
    return capture_control_cleanup_process(actual, &error) && c.store.owner_sid == actual.store.owner_sid && c.process_id == actual.process_id &&
        c.process_created == actual.process_created && c.os_session_id == actual.os_session_id;
}
bool request_valid(const ControlCleanupReceiveRecoveryRequest& r, std::string* error, bool current = true) {
    if (!r.journal || !r.history || !r.exited || (current && (!r.history->current(*r.journal) ||
            (r.resumed ? !r.resumed->current(*r.journal) || !r.resumed->available_for_restart() : !r.history->recovery_session().empty()))) ||
        !r.exited->matches(r.resumed ? r.resumed->context() : r.history->context()) ||
        !r.history->original_data_open() || r.history->checkpoint().ordinal != r.history->acknowledged_checkpoints())
        return fail(error, "recovery verification needs the exact latest open checkpoint and actual original producer exit");
    const auto& old = r.history->context(); const auto& offer = r.history->checkpoint().binding.offer;
    if (r.resumed && (r.resumed->original_history() != r.history || !r.original_exited || !r.original_exited->matches(old) ||
        r.resumed->context().store != old.store || r.resumed->context().subject != old.subject || r.resumed->publication_attempted() ||
        r.resumed->native_publication_observed() || r.resumed->publication_confirmed() ||
        !r.resumed->latest_checkpoint() ||
        r.owner.runtime_id == r.resumed->context().runtime_id || r.owner.session_id == r.resumed->context().session_id ||
        r.offer.generation == r.resumed->offer().generation)) return fail(error, "restart verification needs the exact latest unpublished resumed prefix, both actual producer exits and a new generation");
    if (!r.resumed && r.original_exited) return fail(error, "original recovery cannot substitute a later-generation exit context");
    if (r.owner.store != old.store || r.owner.subject != old.subject || r.owner.subject.empty() || !actual_owner(r.owner) ||
        !nonce(r.owner.runtime_id) || !nonce(r.owner.session_id) || !r.owner.connection_id || !r.owner.policy_serial ||
        r.owner.runtime_id == old.runtime_id || r.owner.session_id == old.session_id ||
        std::none_of(r.owner.revision.begin(), r.owner.revision.end(), [](auto v) { return v; }))
        return fail(error, "recovery verification has no distinct actual new process/session and exact original host/account");
    if (!r.offer.transfer_id || !nonce(r.offer.generation) || r.offer.generation == offer.generation || r.offer.size != offer.size ||
        r.offer.digest != offer.digest || r.offer.final_leaf != offer.final_leaf)
        return fail(error, "recovery verification changed the original offer or reused its generation");
    return true;
}
}
std::shared_ptr<const ControlCleanupReceiveRecoveryGrant> HostSecurity::authorize_receive_recovery(
    const ControlCleanupReceiveRecoveryRequest& request, const ClientHello& hello, const std::string& peer_address,
    int64_t now, const TicketRequest* ticket, std::string* error) {
    return mint_receive_recovery(request, hello, peer_address, now, ticket, true, error);
}
std::shared_ptr<const ControlCleanupReceiveRecoveryGrant> HostSecurity::mint_receive_recovery(
    const ControlCleanupReceiveRecoveryRequest& request, const ClientHello& hello, const std::string& peer_address,
    int64_t now, const TicketRequest* ticket, bool original_current, std::string* error) {
    if (error) error->clear();
    auto reject = [&](const char* message) -> std::shared_ptr<const ControlCleanupReceiveRecoveryGrant> { fail(error, message); return {}; };
    if (!ticket) return reject("recovery verification requires a fresh signed ticket and possession proof");
    if (!request_valid(request, error, original_current)) return {};
    Config cfg; std::shared_ptr<const void> security_owner;
    { std::lock_guard lock(mutex_); cfg = config_; security_owner = recovery_owner_; }
    if (cfg.device_id != request.owner.store.host_id || !fingerprint_matches(cfg.host_fingerprint, request.owner.store.host_fingerprint))
        return reject("recovery verification host does not match the actual security instance");
    // Perform the real verifier/possession/local-auth path. A caller-supplied
    // Result, public boolean or copied journal context cannot mint a grant.
    const auto admitted = evaluate(hello, peer_address, now, ticket);
    if (admitted.decision != Decision::Allow || !admitted.via_access_ticket || (admitted.permissions & required) != required ||
        admitted.ticket_subject != request.owner.subject || admitted.ticket_control_role_revision != request.owner.revision ||
        admitted.ticket_control_policy_serial != request.owner.policy_serial || admitted.ticket_expires_at <= now ||
        admitted.ticket_id.empty() || admitted.ticket_key_id.empty())
        return reject("fresh v2 ticket, current role, required recovery capabilities or unattended local admission was refused");
    auto grant = std::shared_ptr<ControlCleanupReceiveRecoveryGrant>(new ControlCleanupReceiveRecoveryGrant);
    grant->request_ = request; grant->ticket_ = ticket->signed_ticket; grant->ticket_id_ = admitted.ticket_id; grant->ticket_key_ = admitted.ticket_key_id;
    grant->expires_ = admitted.ticket_expires_at; grant->permissions_ = admitted.permissions; grant->policy_version_ = admitted.ticket_policy_version;
    grant->security_owner_ = std::move(security_owner);
    grant->proof_ = {'C','R','V',static_cast<uint8_t>(request.resumed ? '2' : '1')}; context(grant->proof_, request.owner); context(grant->proof_, request.history->context());
    auto b = request.history->checkpoint().binding; b.offer = request.offer; Bytes encoded;
    if (!encode_file_receive_binding(b, encoded, error)) return {};
    hash(grant->proof_, encoded); hash(grant->proof_, request.history->evidence()); hash(grant->proof_, request.exited->evidence()); hash(grant->proof_, grant->ticket_);
    text(grant->proof_, grant->ticket_id_); text(grant->proof_, grant->ticket_key_); number(grant->proof_, grant->expires_); number(grant->proof_, grant->permissions_, 4);
    if (request.resumed) {
        context(grant->proof_, request.resumed->context()); hash(grant->proof_, request.resumed->evidence()); hash(grant->proof_, request.original_exited->evidence());
        number(grant->proof_, grant->checkpoint_ordinal()); number(grant->proof_, grant->checkpoint_offset());
        grant->proof_.insert(grant->proof_.end(), grant->checkpoint_digest().begin(), grant->checkpoint_digest().end());
    }
    if (!(original_current ? receive_recovery_current(*grant, now, error) : receive_recovery_authority_current(*grant, now, error))) return {};
    return grant;
}
bool HostSecurity::receive_recovery_current(const ControlCleanupReceiveRecoveryGrant& grant, int64_t now, std::string* error) {
    if (error) error->clear();
    if (!request_valid(grant.request_, error)) return false;
    return receive_recovery_authority_current(grant, now, error);
}
bool HostSecurity::receive_recovery_authority_current(const ControlCleanupReceiveRecoveryGrant& grant, int64_t now, std::string* error) {
    if (now < 0 || now >= grant.expires_ || !request_valid(grant.request_, error, false)) return fail(error, "recovery verification grant expired or its original/new owner evidence is stale");
    std::lock_guard lock(mutex_);
    const auto& owner = grant.request_.owner;
    if (grant.security_owner_ != recovery_owner_ || config_.device_id != owner.store.host_id || !fingerprint_matches(config_.host_fingerprint, owner.store.host_fingerprint) || !tickets_)
        return fail(error, "recovery verification grant belongs to a different security instance or host");
    const auto marker = read_managed_policy_state(config_.policy_state);
    if (!marker.readable || !marker.managed || marker.policy_version != grant.policy_version_ || !refresh_control_policy_locked(marker.control_policy, error))
        return fail(error, "current managed recovery policy or version is unavailable");
    AccessTicket ticket;
    const auto accepted = tickets_->inspect(grant.ticket_, owner.store.host_id, owner.store.host_fingerprint, now, &ticket);
    uint32_t ceiling = 0;
    if (accepted != TicketError::None || ticket.id != grant.ticket_id_ || ticket.key_id != grant.ticket_key_ || ticket.subject != owner.subject ||
        ticket.control_role_revision != owner.revision || !control_policies_.allows(ticket, &ceiling, error) || control_policies_.serial() < owner.policy_serial ||
        (grant.permissions_ & ticket.permissions & config_.default_permissions & marker.permission_ceiling & ceiling & required) != required)
        return fail(error, "recovery verification ticket/key, role or required capabilities are no longer current");
    return true;
}
bool ControlCleanupReceiveRecoveryClaim::current(HostSecurity& security, int64_t now, std::string* error) const {
    if (error) error->clear();
    if (!journal_->receive_claim_current(*this) || (grant_->request_.resumed ?
        !grant_->request_.resumed->preserved_for_claim(*journal_, owner().session_id, owner().session_id) : !history().preserved_for_claim(*journal_, owner().session_id)))
        return fail(error, "recovery claim or original resource/lineage evidence changed; preserve the original obligations");
    return security.receive_recovery_authority_current(*grant_, now, error);
}
std::shared_ptr<const ControlCleanupReceiveResumeGrant> HostSecurity::authorize_receive_resume(
    const std::shared_ptr<const ControlCleanupReceiveVerification>& verification, const ControlCleanupContext& owner,
    const ClientHello& hello, const std::string& peer, int64_t now, const TicketRequest* ticket, std::string* error) {
    if (error) error->clear();
    if (!verification) { fail(error, "resume requires its actual completed verification owner"); return {}; }
    const auto request = verification->resume_request(owner);
    if (!verification->resume_ready(*request.journal, verification->recovery_session()) || owner.session_id == verification->recovery_session() ||
        owner.runtime_id == verification->recovery_context().runtime_id) {
        fail(error, "resume requires an independently ended verification and a new owner session"); return {};
    }
    auto authority = mint_receive_recovery(request, hello, peer, now, ticket, false, error);
    if (!authority) return {};
    auto grant = std::shared_ptr<ControlCleanupReceiveResumeGrant>(new ControlCleanupReceiveResumeGrant);
    grant->authority_ = std::move(authority); grant->verification_ = verification;
    grant->sequence_ = request.journal->sequence(); grant->head_ = request.journal->head();
    grant->proof_ = {'C','R','U','1'}; hash(grant->proof_, grant->authority_->evidence()); hash(grant->proof_, verification->evidence());
    hash(grant->proof_, verification->terminal_evidence()); number(grant->proof_, grant->sequence_);
    grant->proof_.insert(grant->proof_.end(), grant->head_.begin(), grant->head_.end());
    if (!receive_resume_current(*grant, now, error)) return {};
    return grant;
}
bool HostSecurity::receive_resume_current(const ControlCleanupReceiveResumeGrant& grant, int64_t now, std::string* error) {
    const auto& journal = *grant.authority_->request_.journal;
    if (journal.sequence() != grant.sequence_ || journal.head() != grant.head_ ||
        !grant.verification_->resume_ready(journal, grant.verification_->recovery_session()))
        return fail(error, "resume predecessor evidence or sealed chain point changed");
    return receive_recovery_authority_current(*grant.authority_, now, error);
}
bool ControlCleanupReceiveResumeClaim::current(HostSecurity& security, int64_t now, std::string* error) const {
    if (error) error->clear();
    if (!journal_->receive_resume_claim_current(*this) || !grant_->verification_->resume_ready(*journal_, owner().session_id))
        return fail(error, "resume claim or its exact original/predecessor evidence changed");
    return security.receive_recovery_authority_current(*grant_->authority_, now, error);
}
} // namespace chast
