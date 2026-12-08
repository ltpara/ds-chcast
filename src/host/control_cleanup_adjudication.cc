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
bool application_resource_kind(ControlCleanupResourceKind kind) {
    switch (kind) {
    case ControlCleanupResourceKind::BlockInput: case ControlCleanupResourceKind::Clipboard:
    case ControlCleanupResourceKind::ClipboardStaging: case ControlCleanupResourceKind::Media:
    case ControlCleanupResourceKind::FileReceive: case ControlCleanupResourceKind::FileSource:
    case ControlCleanupResourceKind::Recording: case ControlCleanupResourceKind::Elevation:
    case ControlCleanupResourceKind::Display: case ControlCleanupResourceKind::Wallpaper:
    case ControlCleanupResourceKind::Power: return true;
    default: return false;
    }
}
void number(Bytes& b, uint64_t n, unsigned width = 8) { for (unsigned i = 0; i < width; ++i) b.push_back(static_cast<uint8_t>(n >> (8 * i))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 4); b.insert(b.end(), s.begin(), s.end()); }
void hash(Bytes& b, const Bytes& v) { std::array<uint8_t, 32> h{}; SHA256(v.data(), v.size(), h.data()); b.insert(b.end(), h.begin(), h.end()); }
Bytes resource_state(const ControlCleanupResource& resource) {
    Bytes state{'C','J','S','1'}; number(state, resource.id); number(state, static_cast<uint8_t>(resource.kind), 1);
    number(state, static_cast<uint8_t>(resource.disposition), 1); number(state, resource.effect_pending, 1);
    number(state, resource.effect_not_submitted, 1); number(state, resource.effect_sequence);
    number(state, resource.cleanup_records_remaining); number(state, resource.prepared.size(), 4);
    state.insert(state.end(), resource.prepared.begin(), resource.prepared.end());
    number(state, resource.effect_intent.size(), 4); state.insert(state.end(), resource.effect_intent.begin(), resource.effect_intent.end());
    number(state, resource.effect_result.size(), 4); state.insert(state.end(), resource.effect_result.begin(), resource.effect_result.end());
    number(state, resource.retirement_evidence.size(), 4); state.insert(state.end(), resource.retirement_evidence.begin(), resource.retirement_evidence.end());
    text(state, resource.recovery_session); return state;
}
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
bool ControlCleanupAdjudicationClaim::record_resolved_resource(const std::string& source_session, uint64_t source_resource,
    uint64_t participant_resource, const std::string& binding_session, uint64_t binding_resource,
    uint8_t role, std::string* error) {
    if (error) error->clear();
    if (!journal_ || !source_resource || !participant_resource || !binding_resource || !role ||
        participant_resource_id(binding_session, binding_resource, role) != participant_resource ||
        !journal_->adjudication_claim_current(*this))
        return fail(error, "source resolution does not belong to the current adjudication participant mapping");
    const ControlCleanupResource* source = nullptr;
    const ControlCleanupResource* binding = nullptr;
    for (const auto* session : lineage().sessions()) {
        if (session->context.session_id != source_session && session->context.session_id != binding_session) continue;
        for (const auto& resource : session->resources) {
            if (session->context.session_id == source_session && resource.id == source_resource) source = &resource;
            if (session->context.session_id == binding_session && resource.id == binding_resource) binding = &resource;
        }
    }
    if (!source || !binding) return fail(error, "source resolution omits its exact sealed source or participant binding resource");
    if (source->disposition == ControlCleanupDisposition::Verified && !source->effect_pending) return true;
    const auto sessions = journal_->sessions();
    const auto owner = std::find_if(sessions.begin(), sessions.end(), [&](const auto& session) { return session.context == this->owner(); });
    if (owner == sessions.end()) return fail(error, "source resolution adjudication owner disappeared");
    const auto participant = std::find_if(owner->resources.begin(), owner->resources.end(),
        [participant_resource](const auto& resource) { return resource.id == participant_resource; });
    if (participant == owner->resources.end() || participant->disposition != ControlCleanupDisposition::Verified ||
        participant->effect_pending || participant->retirement_evidence.empty())
        return fail(error, "source resolution participant has no independently verified terminal proof");
    if (source->disposition == ControlCleanupDisposition::Abandoned)
        return fail(error, "an abandoned source effect cannot be cleared by a participant certificate");
    ResolvedResource resolution;
    resolution.participant_session = owner->context.session_id; resolution.participant_resource = participant_resource;
    resolution.binding_session = binding_session; resolution.binding_resource = binding_resource;
    resolution.role = role; resolution.proof = participant->retirement_evidence;
    Bytes certificate{'C','J','R','1'};
    text(certificate, source_session); number(certificate, source_resource); text(certificate, resolution.participant_session);
    number(certificate, participant_resource); text(certificate, binding_session); number(certificate, binding_resource);
    number(certificate, role, 1); hash(certificate, resolution.proof);
    const auto certificate_resource = participant_resource_id(source_session, source_resource, 13);
    auto read_certificate = [&]() -> std::optional<ControlCleanupResource> {
        for (const auto& session : journal_->sessions()) if (session.context == this->owner())
            for (const auto& resource : session.resources) if (resource.id == certificate_resource) return resource;
        return std::nullopt;
    };
    auto saved = read_certificate();
    if (saved && saved->prepared != certificate)
        return fail(error, "source certificate ID is already bound to different adjudication evidence");
    if (!saved) {
        if (!journal_->prepare_with_cleanup(this->owner().session_id, certificate_resource, source->kind, certificate, 3, error)) {
            saved = read_certificate();
            if (!saved || saved->prepared != certificate) return false;
        } else saved = read_certificate();
    }
    if (!saved) return fail(error, "durable source resolution certificate disappeared after preparation");
    if (saved->disposition == ControlCleanupDisposition::Abandoned)
        return fail(error, "source resolution certificate is abandoned");
    if (saved->disposition == ControlCleanupDisposition::Verified) {
        if (saved->retirement_evidence != certificate)
            return fail(error, "source resolution certificate terminal differs from its preparation");
    } else {
        if (saved->disposition == ControlCleanupDisposition::Open &&
            !journal_->retire(this->owner().session_id, certificate_resource, error)) return false;
        if (!journal_->verify(this->owner().session_id, certificate_resource, certificate, error)) {
            saved = read_certificate();
            if (!saved || saved->disposition != ControlCleanupDisposition::Verified || saved->retirement_evidence != certificate)
                return false;
        }
    }
    const auto key = std::make_pair(source_session, source_resource);
    std::lock_guard guard(resources_mutex_);
    const auto [found, inserted] = resolved_resources_.emplace(key, resolution);
    if (!inserted && found->second != resolution)
        return fail(error, "source resolution was already bound to a different terminal participant proof");
    return true;
}
bool ControlCleanupAdjudicationClaim::record_exit_only_resources(std::string* error) {
    if (error) error->clear();
    if (!journal_ || !journal_->adjudication_claim_current(*this))
        return fail(error, "producer-exit recovery needs the current adjudication fence");
    for (const auto* session : lineage().sessions()) for (const auto& source : session->resources) {
        const bool no_effect_state = !source.effect_pending && !source.effect_not_submitted && !source.effect_sequence &&
            source.effect_intent.empty() && source.effect_result.empty() && source.retirement_evidence.empty() &&
            source.disposition != ControlCleanupDisposition::Verified && source.disposition != ControlCleanupDisposition::Abandoned;
        const bool transport = source.kind == ControlCleanupResourceKind::Transport && no_effect_state &&
            source.prepared == Bytes{'C','T','S','1'};
        const bool input_placeholder = source.kind == ControlCleanupResourceKind::Input && no_effect_state &&
            (source.prepared == Bytes{'C','I','P','1'} || source.prepared == Bytes{'C','I','P','2'});
        const bool application_placeholder = application_resource_kind(source.kind) && no_effect_state &&
            source.prepared.size() == 5 && std::equal(source.prepared.begin(), source.prepared.begin() + 4, "CSP1") &&
            source.prepared[4] == static_cast<uint8_t>(source.kind);
        if (!transport && !input_placeholder && !application_placeholder) continue;
        std::shared_ptr<const ControlCleanupProducerExit> observed;
        for (const auto& exit : producer_observation().exits()) if (exit && exit->original() == session->context && exit->matches(session->context)) {
            if (observed) { observed.reset(); break; }
            observed = exit;
        }
        if (!observed || (observed->outcome() != ControlCleanupProducerExit::Outcome::Exited &&
            observed->outcome() != ControlCleanupProducerExit::Outcome::PidReused &&
            observed->outcome() != ControlCleanupProducerExit::Outcome::Absent)) continue;
        auto exit = observed->evidence(); if (exit.size() > 45) exit.resize(45);
        if (exit.size() != 45) continue;
        const uint8_t role = transport ? uint8_t{14} : uint8_t{15};
        Bytes preparation = transport ? Bytes{'C','T','P','1'} : Bytes{'C','N','P','1'};
        text(preparation, session->context.session_id); number(preparation, source.id);
        hash(preparation, resource_state(source)); number(preparation, exit.size(), 4); preparation.insert(preparation.end(), exit.begin(), exit.end());
        const auto participant_id = participant_resource_id(session->context.session_id, source.id, role);
        auto participant = [&]() -> std::optional<ControlCleanupResource> {
            for (const auto& owner : journal_->sessions()) if (owner.context == this->owner())
                for (const auto& resource : owner.resources) if (resource.id == participant_id) return resource;
            return std::nullopt;
        }();
        if (participant && participant->prepared != preparation)
            return fail(error, "transport exit participant is bound to different source or process evidence");
        if (!participant) {
            if (!journal_->prepare_with_cleanup(this->owner().session_id, participant_id,
                source.kind, preparation, 3, error)) {
                return fail(error, "cannot persist transport process-exit participant");
            }
            for (const auto& owner : journal_->sessions()) if (owner.context == this->owner())
                for (const auto& resource : owner.resources) if (resource.id == participant_id) participant = resource;
        }
        if (!participant) return fail(error, "transport exit participant disappeared after preparation");
        Bytes terminal = transport ? Bytes{'C','T','E','1'} : Bytes{'C','N','E','1'}; hash(terminal, preparation);
        if (participant->disposition == ControlCleanupDisposition::Abandoned ||
            (participant->disposition == ControlCleanupDisposition::Verified && participant->retirement_evidence != terminal))
            return fail(error, "producer-exit participant conflicts with its exact source or exit evidence");
        if (participant->disposition == ControlCleanupDisposition::Open &&
            !journal_->retire(this->owner().session_id, participant_id, error)) return false;
        if (participant->disposition != ControlCleanupDisposition::Verified &&
            !journal_->verify(this->owner().session_id, participant_id, terminal, error)) return false;
        if (!record_resolved_resource(session->context.session_id, source.id, participant_id,
            session->context.session_id, source.id, role, error)) return false;
    }
    return true;
}
bool ControlCleanupAdjudicationClaim::finalize(HostSecurity& security, int64_t now, std::string* error) {
    if (error) error->clear();
    return journal_ && journal_->finalize_adjudication_claim(*this, security, now, error);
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
