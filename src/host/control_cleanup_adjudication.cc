#define NOMINMAX
#include "chast/control_cleanup_adjudication.h"
#include "chast/host_security.h"
#include "chast/host_settings.h"
#include "chast/identity.h"
#include <windows.h>
#include <openssl/sha.h>
#include <algorithm>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
// This coordination admission covers the clipboard/file transaction. Other
// native resources require their own capability-specific backend admission.
constexpr uint32_t required = kPermissionFileTransfer | kPermissionClipboard;
bool fail(std::string* error, const char* message) { if (error) *error = message; return false; }
void number(Bytes& b, uint64_t n, unsigned width = 8) { for (unsigned i = 0; i < width; ++i) b.push_back(static_cast<uint8_t>(n >> (8 * i))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 4); b.insert(b.end(), s.begin(), s.end()); }
void hash(Bytes& b, const Bytes& v) { std::array<uint8_t, 32> h{}; SHA256(v.data(), v.size(), h.data()); b.insert(b.end(), h.begin(), h.end()); }
bool nonce(const std::string& s) { return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }); }
void context(Bytes& b, const ControlCleanupContext& c) {
    text(b, c.store.host_id); text(b, c.store.host_fingerprint); text(b, c.store.owner_sid); text(b, c.runtime_id); text(b, c.session_id);
    number(b, c.connection_id); text(b, c.subject); b.insert(b.end(), c.revision.begin(), c.revision.end()); number(b, c.policy_serial);
    number(b, c.os_session_id, 4); number(b, c.process_id, 4); number(b, c.process_created);
}
bool request_valid(const ControlCleanupAdjudicationRequest& r, bool current, std::string* error) {
    if (!r.journal || !r.producers || !r.producers->lineage() || (current && !r.producers->current(*r.journal)))
        return fail(error, "adjudication requires the complete current source and every actual producer exit");
    const auto& lineage = *r.producers->lineage();
    const auto& original = lineage.original().context;
    HANDLE token = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) { CloseHandle(token); return fail(error, "adjudication cannot use a caller thread impersonation token"); }
    if (GetLastError() != ERROR_NO_TOKEN) return fail(error, "cannot query adjudication caller token");
    ControlCleanupContext actual;
    if (!capture_control_cleanup_process(actual, error) || r.owner.store != original.store || r.owner.store.owner_sid != actual.store.owner_sid ||
        r.owner.process_id != actual.process_id || r.owner.process_created != actual.process_created || r.owner.os_session_id != actual.os_session_id ||
        r.owner.subject.empty() || r.owner.subject != original.subject || !nonce(r.owner.session_id) || !nonce(r.owner.runtime_id) ||
        !r.owner.connection_id || !r.owner.policy_serial || std::none_of(r.owner.revision.begin(), r.owner.revision.end(), [](auto v) { return v; }) ||
        r.producers->exits().size() != lineage.sessions().size())
        return fail(error, "adjudication requires a distinct actual owner and exact original host/store/account");
    for (size_t n = 0; n < lineage.sessions().size(); ++n) {
        const auto& prior = lineage.sessions()[n]->context;
        if (r.owner.session_id == prior.session_id || r.owner.runtime_id == prior.runtime_id ||
            (r.owner.process_id == prior.process_id && r.owner.process_created == prior.process_created) || !r.producers->exits()[n]->matches(prior))
            return fail(error, "adjudication omits an actual departed participant or reuses its owner identity");
    }
    return true;
}
}
std::shared_ptr<const ControlCleanupAdjudicationGrant> HostSecurity::authorize_cleanup_adjudication(
    const ControlCleanupAdjudicationRequest& request, const ClientHello& hello, const std::string& peer,
    int64_t now, const TicketRequest* ticket, std::string* error) {
    if (error) error->clear();
    auto reject = [&](const char* why) -> std::shared_ptr<const ControlCleanupAdjudicationGrant> { fail(error, why); return {}; };
    if (!ticket) return reject("adjudication needs a fresh signed ticket and possession proof");
    if (!request_valid(request, true, error)) return {};
    Config cfg; std::shared_ptr<const void> seal;
    { std::lock_guard lock(mutex_); cfg = config_; seal = recovery_owner_; }
    if (cfg.device_id != request.owner.store.host_id || !fingerprint_matches(cfg.host_fingerprint, request.owner.store.host_fingerprint))
        return reject("adjudication belongs to another actual security host");
    const auto admitted = evaluate(hello, peer, now, ticket);
    if (admitted.decision != Decision::Allow || !admitted.via_access_ticket || (admitted.permissions & required) != required ||
        admitted.ticket_subject != request.owner.subject || admitted.ticket_control_role_revision != request.owner.revision ||
        admitted.ticket_control_policy_serial != request.owner.policy_serial || admitted.ticket_expires_at <= now ||
        admitted.ticket_id.empty() || admitted.ticket_key_id.empty())
        return reject("adjudication v2 ticket, possession, current role/capabilities or unattended local admission was refused");
    auto grant = std::shared_ptr<ControlCleanupAdjudicationGrant>(new ControlCleanupAdjudicationGrant);
    grant->request_ = request; grant->security_owner_ = std::move(seal); grant->ticket_ = ticket->signed_ticket;
    grant->ticket_id_ = admitted.ticket_id; grant->ticket_key_ = admitted.ticket_key_id; grant->expires_ = admitted.ticket_expires_at;
    grant->permissions_ = admitted.permissions; grant->policy_version_ = admitted.ticket_policy_version;
    grant->proof_ = {'C','A','G','1'}; context(grant->proof_, request.owner); context(grant->proof_, grant->lineage().original().context);
    hash(grant->proof_, grant->lineage().evidence()); hash(grant->proof_, request.producers->evidence()); hash(grant->proof_, grant->ticket_);
    text(grant->proof_, grant->ticket_id_); text(grant->proof_, grant->ticket_key_); number(grant->proof_, grant->expires_);
    number(grant->proof_, grant->permissions_, 4); number(grant->proof_, grant->policy_version_, 4);
    // Preserve the exact verified challenge message and client signature for
    // later audit; neither a password nor a re-usable authority is persisted.
    const Bytes client_nonce(hello.nonce.begin(), hello.nonce.end());
    const auto possession = access_ticket_proof_message(request.owner.store.host_id, request.owner.store.host_fingerprint,
        ticket->host_nonce, client_nonce, ticket->signed_ticket);
    number(grant->proof_, possession.size(), 4); grant->proof_.insert(grant->proof_.end(), possession.begin(), possession.end());
    number(grant->proof_, ticket->proof.size(), 4); grant->proof_.insert(grant->proof_.end(), ticket->proof.begin(), ticket->proof.end());
    if (!cleanup_adjudication_current(*grant, now, error)) return {};
    return grant;
}
bool HostSecurity::cleanup_adjudication_current(const ControlCleanupAdjudicationGrant& grant, int64_t now, std::string* error) {
    if (error) error->clear();
    return request_valid(grant.request_, true, error) && cleanup_adjudication_authority_current(grant, now, error);
}
bool HostSecurity::cleanup_adjudication_authority_current(const ControlCleanupAdjudicationGrant& grant, int64_t now, std::string* error) {
    if (now < 0 || now >= grant.expires_ || !request_valid(grant.request_, false, error)) return fail(error, "adjudication grant expired or its actual owner/producer evidence changed");
    std::lock_guard lock(mutex_);
    const auto& owner = grant.owner();
    if (grant.security_owner_ != recovery_owner_ || config_.device_id != owner.store.host_id ||
        !fingerprint_matches(config_.host_fingerprint, owner.store.host_fingerprint) || !tickets_)
        return fail(error, "adjudication grant belongs to another security instance/configuration");
    const auto marker = read_managed_policy_state(config_.policy_state);
    if (!marker.readable || !marker.managed || marker.policy_version != grant.policy_version_ || !refresh_control_policy_locked(marker.control_policy, error))
        return fail(error, "current adjudication managed policy is unavailable");
    AccessTicket ticket; uint32_t ceiling = 0;
    const auto inspected = tickets_->inspect(grant.ticket_, owner.store.host_id, owner.store.host_fingerprint, now, &ticket);
    if (inspected != TicketError::None || ticket.id != grant.ticket_id_ || ticket.key_id != grant.ticket_key_ || ticket.subject != owner.subject ||
        ticket.control_role_revision != owner.revision || !control_policies_.allows(ticket, &ceiling, error) || control_policies_.serial() < owner.policy_serial ||
        (grant.permissions_ & ticket.permissions & config_.default_permissions & marker.permission_ceiling & ceiling & required) != required)
        return fail(error, "adjudication ticket/key, role or required capabilities are no longer current");
    return true;
}
bool ControlCleanupAdjudicationClaim::current(HostSecurity& security, int64_t now, std::string* error) const {
    if (error) error->clear();
    if (!journal_->adjudication_claim_current(*this)) return fail(error, "adjudication claim or its complete original/participant fence changed");
    return security.cleanup_adjudication_authority_current(*grant_, now, error);
}
uint64_t ControlCleanupAdjudicationClaim::participant_resource_id(const std::string& source_session,
    uint64_t source_resource, uint8_t role) {
    Bytes input{'C','P','I','D',role};
    text(input, source_session); number(input, source_resource);
    std::array<uint8_t, 32> digest{}; SHA256(input.data(), input.size(), digest.data());
    uint64_t value = UINT64_C(0x4000000000000000);
    for (unsigned n = 0; n != 7; ++n) value |= uint64_t(digest[n]) << (8 * n);
    // 64 is reserved by the adjudication claim itself. Keeping the high bit
    // clear also leaves room for a future journal namespace check.
    if (value == 64) value = 65;
    return value;
}
}
