#define NOMINMAX
#include "chast/control_cleanup_adjudication.h"
#include "control_cleanup_zero_effect.h"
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
class WallpaperBaselineAttempt {
    std::mutex& mutex_;
    std::set<std::pair<std::string, uint64_t>>& completed_;
    std::set<std::pair<std::string, uint64_t>>& in_progress_;
    std::pair<std::string, uint64_t> key_;
    bool complete_ = false;
public:
    WallpaperBaselineAttempt(std::mutex& mutex,
        std::set<std::pair<std::string, uint64_t>>& completed,
        std::set<std::pair<std::string, uint64_t>>& in_progress,
        std::pair<std::string, uint64_t> key)
        : mutex_(mutex), completed_(completed), in_progress_(in_progress), key_(std::move(key)) {}
    ~WallpaperBaselineAttempt() {
        std::lock_guard guard(mutex_);
        in_progress_.erase(key_);
        if (complete_) completed_.insert(key_);
    }
    void complete() { complete_ = true; }
};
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
bool ControlCleanupAdjudicationClaim::recover_wallpaper_baselines(HostSecurity& security, int64_t now,
    WallpaperApiProvider api, WallpaperDesktopProvider desktop_provider, std::string* error) {
    if (error) error->clear();
    if (!journal_ || !journal_->adjudication_claim_current(*this))
        return fail(error, "Wallpaper baseline recovery needs the current adjudication fence");
    if (!desktop_provider) desktop_provider = capture_wallpaper_desktop;

    const auto owner_sessions = journal_->sessions();
    const auto owner = std::find_if(owner_sessions.begin(), owner_sessions.end(), [&](const auto& session) {
        return session.context == this->owner();
    });
    if (owner == owner_sessions.end()) return fail(error, "Wallpaper successor owner disappeared");

    bool all_attempts_recorded = true;
    for (const auto* source_session : lineage().sessions()) for (const auto& source : source_session->resources) {
        if (source.kind != ControlCleanupResourceKind::Wallpaper || source.id < 64 || source.prepared.size() < 4 ||
            !std::equal(source.prepared.begin(), source.prepared.begin() + 4, "CWL1") ||
            source.disposition == ControlCleanupDisposition::Verified || source.disposition == ControlCleanupDisposition::Abandoned)
            continue;
        const auto key = std::make_pair(source_session->context.session_id, source.id);
        {
            std::lock_guard guard(resources_mutex_);
            if (wallpaper_baselines_.contains(key)) continue;
            if (!wallpaper_baselines_in_progress_.insert(key).second) {
                all_attempts_recorded = false;
                continue;
            }
        }
        WallpaperBaselineAttempt attempt(resources_mutex_, wallpaper_baselines_, wallpaper_baselines_in_progress_, key);

        std::vector<ControlCleanupRecord> source_records;
        for (const auto& record : lineage().source()->records())
            if (record.session == key.first && record.operation.resource == source.id)
                source_records.push_back(record.operation);
        control_cleanup_detail::WallpaperBaselineRecoveryHistory original;
        if (!control_cleanup_detail::wallpaper_baseline_recovery_history(
                source, *source_session, source_records, original)) continue;

        std::shared_ptr<const ControlCleanupProducerExit> exited;
        for (const auto& candidate : producer_observation().exits()) if (candidate &&
            candidate->original() == source_session->context && candidate->matches(source_session->context)) {
            if (exited) { exited.reset(); break; }
            exited = candidate;
        }
        if (!exited || (exited->outcome() != ControlCleanupProducerExit::Outcome::Exited &&
            exited->outcome() != ControlCleanupProducerExit::Outcome::PidReused &&
            exited->outcome() != ControlCleanupProducerExit::Outcome::Absent)) continue;
        auto exit = exited->evidence(); if (exit.size() > 45) exit.resize(45);
        if (exit.size() != 45) continue;

        Bytes source_state = resource_state(source);
        std::array<uint8_t, 32> source_digest{};
        SHA256(source_state.data(), source_state.size(), source_digest.data());
        const auto participant_id = participant_resource_id(key.first, source.id, 18);
        std::vector<uint64_t> operation_ids;
        std::vector<std::vector<uint8_t>> operation_proofs;
        std::vector<uint64_t> durable_operation_ids;
        std::vector<std::vector<uint8_t>> durable_operation_proofs;
        std::vector<WallpaperApi> operation_apis;
        std::vector<WallpaperResult> operation_results;
        uint8_t outcome = original.removal_submitted ? 0 : 3; // 1 restored, 2 external change, 3 no setter submitted
        bool source_operations_valid = true;

        auto claimant_sessions = journal_->sessions();
        auto claimant = std::find_if(claimant_sessions.begin(), claimant_sessions.end(), [&](const auto& session) {
            return session.context == this->owner();
        });
        if (claimant == claimant_sessions.end()) return fail(error, "Wallpaper successor owner disappeared while rebuilding its operation history");
        const auto existing_participant = std::find_if(claimant->resources.begin(), claimant->resources.end(),
            [&](const auto& resource) { return resource.id == participant_id; });
        if (existing_participant != claimant->resources.end() &&
            (existing_participant->kind != ControlCleanupResourceKind::Wallpaper ||
             existing_participant->prepared.size() < 4 ||
             !std::equal(existing_participant->prepared.begin(), existing_participant->prepared.begin() + 4, "CWP3")))
            return fail(error, "Wallpaper baseline participant ID is occupied by another durable resource");

        const auto read_number = [](const Bytes& bytes, size_t& at, unsigned width, uint64_t& value) {
            if (width > 8 || at > bytes.size() || bytes.size() - at < width) return false;
            value = 0;
            for (unsigned index = 0; index < width; ++index) value |= uint64_t(bytes[at++]) << (8 * index);
            return true;
        };
        // A later generation cannot replace an unresolved predecessor intent
        // with a fresh query; first prove every inherited attempt is terminal.
        bool prior_operations_terminal = true;
        for (const auto* prior_session : lineage().sessions()) {
            for (const auto& resource : prior_session->resources) {
                if (resource.prepared.size() < 4 || !std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CWO1")) continue;
                const auto& prepared = resource.prepared;
                size_t at = 4; uint64_t source_length = 0, source_resource_id = 0;
                if (!read_number(prepared, at, 4, source_length) || source_length > 32 ||
                    at > prepared.size() || prepared.size() - at < source_length + 8)
                    return fail(error, "Wallpaper predecessor operation binding is malformed");
                const std::string operation_source(prepared.begin() + at,
                    prepared.begin() + at + static_cast<std::ptrdiff_t>(source_length));
                at += static_cast<size_t>(source_length);
                if (!read_number(prepared, at, 8, source_resource_id))
                    return fail(error, "Wallpaper predecessor operation binding is malformed");
                if (operation_source != key.first || source_resource_id != source.id) continue;

                uint64_t bound_api = 0;
                if (source_length != key.first.size() || prepared.size() - at != 97) {
                    prior_operations_terminal = false;
                    break;
                }
                const Bytes bound_source_digest(prepared.begin() + at, prepared.begin() + at + 32); at += 32;
                const Bytes bound_history_digest(prepared.begin() + at, prepared.begin() + at + 32); at += 32;
                if (!read_number(prepared, at, 1, bound_api) || prepared.size() - at != 32 ||
                    bound_source_digest != Bytes(source_digest.begin(), source_digest.end()) ||
                    bound_history_digest != original.digest || resource.kind != ControlCleanupResourceKind::Wallpaper ||
                    resource.disposition != ControlCleanupDisposition::Verified || resource.effect_pending ||
                    resource.effect_sequence != 1) {
                    prior_operations_terminal = false;
                    break;
                }
                const auto api_kind = static_cast<WallpaperApi>(bound_api);
                WallpaperIntent intent; WallpaperResult result;
                std::array<uint8_t, 32> intent_digest{};
                SHA256(resource.effect_intent.data(), resource.effect_intent.size(), intent_digest.data());
                if ((api_kind != WallpaperApi::QueryCurrent && api_kind != WallpaperApi::Restore) ||
                    !std::equal(intent_digest.begin(), intent_digest.end(), prepared.begin() + at) ||
                    !decode_control_cleanup_wallpaper_intent(resource.effect_intent, intent, nullptr) ||
                    intent.object_id != original.object_id || intent.sequence != 1 || !intent.cleanup || intent.api != api_kind ||
                    intent.desktop.process_id != prior_session->context.process_id ||
                    intent.desktop.os_session_id != prior_session->context.os_session_id ||
                    intent.desktop.process_created != prior_session->context.process_created ||
                    intent.desktop.owner_sid != prior_session->context.store.owner_sid ||
                    intent.desktop.os_session_id != original.desktop.session || intent.desktop.owner_sid != original.desktop.sid ||
                    intent.desktop.window_station != original.desktop.station || intent.desktop.desktop != original.desktop.desktop ||
                    (api_kind == WallpaperApi::QueryCurrent && !intent.target.empty()) ||
                    (api_kind == WallpaperApi::Restore && intent.target != original.baseline)) {
                    prior_operations_terminal = false;
                    break;
                }
                Bytes operation_proof;
                if (resource.effect_not_submitted) {
                    if (resource.effect_result != Bytes{'C','I','V','1'}) {
                        prior_operations_terminal = false;
                        break;
                    }
                    operation_proof = Bytes{'C','W','O','N','1'};
                    hash(operation_proof, prepared); hash(operation_proof, resource.effect_intent);
                } else {
                    if (resource.effect_result.empty() ||
                        !decode_control_cleanup_wallpaper_result(resource.effect_result, result, nullptr) ||
                        result.sequence != 1 || result.api != api_kind) {
                        prior_operations_terminal = false;
                        break;
                    }
                    operation_proof = Bytes{'C','W','O','E','1'};
                    hash(operation_proof, prepared); hash(operation_proof, resource.effect_intent);
                    hash(operation_proof, resource.effect_result);
                }
                if (resource.retirement_evidence != operation_proof) {
                    prior_operations_terminal = false;
                    break;
                }
            }
            if (!prior_operations_terminal) break;
        }
        if (!prior_operations_terminal) { all_attempts_recorded = false; continue; }

        std::vector<const ControlCleanupResource*> prior_operations;
        for (const auto& resource : claimant->resources) {
            if (resource.prepared.size() < 4 || !std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CWO1")) continue;
            size_t at = 4; uint64_t source_length = 0, source_resource_id = 0;
            if (!read_number(resource.prepared, at, 4, source_length) || source_length > 32 ||
                at > resource.prepared.size() || resource.prepared.size() - at < source_length + 8)
                return fail(error, "Wallpaper successor operation binding is malformed");
            const std::string operation_source(resource.prepared.begin() + at,
                resource.prepared.begin() + at + static_cast<std::ptrdiff_t>(source_length));
            at += static_cast<size_t>(source_length);
            if (!read_number(resource.prepared, at, 8, source_resource_id))
                return fail(error, "Wallpaper successor operation binding is malformed");
            if (operation_source == key.first && source_resource_id == source.id) prior_operations.push_back(&resource);
        }
        std::sort(prior_operations.begin(), prior_operations.end(), [](const auto* left, const auto* right) {
            return left->id < right->id;
        });
        if (prior_operations.size() > 32) { all_attempts_recorded = false; continue; }
        for (const auto* operation_resource : prior_operations) {
            const auto& prepared = operation_resource->prepared;
            size_t at = 4; uint64_t source_length = 0, source_resource_id = 0, api_number = 0;
            if (!read_number(prepared, at, 4, source_length) || source_length != key.first.size() ||
                at > prepared.size() || prepared.size() - at < source_length + 8 + 32 + 32 + 1 + 32)
                return fail(error, "Wallpaper successor operation preparation is malformed");
            const std::string operation_source(prepared.begin() + at,
                prepared.begin() + at + static_cast<std::ptrdiff_t>(source_length));
            at += static_cast<size_t>(source_length);
            if (!read_number(prepared, at, 8, source_resource_id) || prepared.size() - at != 97)
                return fail(error, "Wallpaper successor operation preparation is malformed");
            const Bytes bound_source_digest(prepared.begin() + at, prepared.begin() + at + 32); at += 32;
            const Bytes bound_history_digest(prepared.begin() + at, prepared.begin() + at + 32); at += 32;
            if (!read_number(prepared, at, 1, api_number) || prepared.size() - at != 32 ||
                operation_source != key.first || source_resource_id != source.id ||
                bound_source_digest != Bytes(source_digest.begin(), source_digest.end()) ||
                bound_history_digest != original.digest || operation_resource->kind != ControlCleanupResourceKind::Wallpaper ||
                operation_resource->effect_pending || operation_resource->effect_sequence != 1) {
                source_operations_valid = false;
                break;
            }
            const auto api_kind = static_cast<WallpaperApi>(api_number);
            WallpaperIntent intent; WallpaperResult result;
            std::array<uint8_t, 32> intent_digest{};
            SHA256(operation_resource->effect_intent.data(), operation_resource->effect_intent.size(), intent_digest.data());
            if (!decode_control_cleanup_wallpaper_intent(operation_resource->effect_intent, intent, nullptr) ||
                !std::equal(intent_digest.begin(), intent_digest.end(), prepared.begin() + at) ||
                (api_kind != WallpaperApi::QueryCurrent && api_kind != WallpaperApi::Restore) ||
                intent.object_id != original.object_id || intent.sequence != 1 || !intent.cleanup || intent.api != api_kind ||
                intent.desktop.process_id != this->owner().process_id ||
                intent.desktop.os_session_id != this->owner().os_session_id ||
                intent.desktop.process_created != this->owner().process_created ||
                intent.desktop.owner_sid != this->owner().store.owner_sid ||
                intent.desktop.os_session_id != original.desktop.session || intent.desktop.owner_sid != original.desktop.sid ||
                intent.desktop.window_station != original.desktop.station || intent.desktop.desktop != original.desktop.desktop ||
                (api_kind == WallpaperApi::QueryCurrent && !intent.target.empty()) ||
                (api_kind == WallpaperApi::Restore && intent.target != original.baseline)) {
                source_operations_valid = false;
                break;
            }
            Bytes operation_proof;
            if (operation_resource->effect_not_submitted) {
                if (operation_resource->effect_result != Bytes{'C','I','V','1'}) {
                    source_operations_valid = false;
                    break;
                }
                operation_proof = Bytes{'C','W','O','N','1'};
                hash(operation_proof, prepared); hash(operation_proof, operation_resource->effect_intent);
            } else {
                if (operation_resource->effect_result.empty() ||
                    !decode_control_cleanup_wallpaper_result(operation_resource->effect_result, result, nullptr) ||
                    result.sequence != 1 || result.api != api_kind) {
                    source_operations_valid = false;
                    break;
                }
                operation_proof = Bytes{'C','W','O','E','1'};
                hash(operation_proof, prepared); hash(operation_proof, operation_resource->effect_intent);
                hash(operation_proof, operation_resource->effect_result);
            }
            if (operation_resource->disposition == ControlCleanupDisposition::Abandoned ||
                (operation_resource->disposition == ControlCleanupDisposition::Verified &&
                 operation_resource->retirement_evidence != operation_proof)) {
                source_operations_valid = false;
                break;
            }
            if (operation_resource->disposition != ControlCleanupDisposition::Verified) {
                if (!journal_->verify(this->owner().session_id, operation_resource->id, operation_proof, error)) {
                    const auto refreshed = journal_->sessions();
                    const auto current_owner = std::find_if(refreshed.begin(), refreshed.end(), [&](const auto& session) {
                        return session.context == this->owner();
                    });
                    const auto current_operation = current_owner == refreshed.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                        std::find_if(current_owner->resources.begin(), current_owner->resources.end(), [&](const auto& resource) {
                            return resource.id == operation_resource->id;
                        });
                    if (current_owner == refreshed.end() || current_operation == current_owner->resources.end() ||
                        current_operation->disposition != ControlCleanupDisposition::Verified ||
                        current_operation->retirement_evidence != operation_proof) {
                        source_operations_valid = false;
                        break;
                    }
                }
            }
            if (operation_resource->effect_not_submitted) {
                durable_operation_ids.push_back(operation_resource->id);
                durable_operation_proofs.push_back(operation_proof);
                continue;
            }
            operation_ids.push_back(operation_resource->id);
            operation_proofs.push_back(operation_proof);
            durable_operation_ids.push_back(operation_resource->id);
            durable_operation_proofs.push_back(operation_proof);
            operation_apis.push_back(api_kind);
            operation_results.push_back(std::move(result));
        }
        if (!source_operations_valid) { all_attempts_recorded = false; continue; }
        if (existing_participant != claimant->resources.end() &&
            existing_participant->disposition == ControlCleanupDisposition::Abandoned) {
            all_attempts_recorded = false;
            continue;
        }

        auto current_desktop = [&](WallpaperDesktopContext& current) {
            std::string identity_error;
            if (!desktop_provider(current, &identity_error)) return false;
            return current.process_id == this->owner().process_id && current.process_created == this->owner().process_created &&
                current.os_session_id == this->owner().os_session_id && current.owner_sid == this->owner().store.owner_sid &&
                current.os_session_id == original.desktop.session && current.owner_sid == original.desktop.sid &&
                current.window_station == original.desktop.station && current.desktop == original.desktop.desktop;
        };
        auto execute = [&](WallpaperApi operation, const std::wstring& target, WallpaperResult& observed) -> bool {
            if (durable_operation_ids.size() >= 32)
                return fail(error, "Wallpaper successor durable operation inventory is exhausted");
            if (!current(security, now, error)) return false;
            WallpaperDesktopContext desktop;
            if (!current_desktop(desktop)) return fail(error, "Wallpaper successor is not on the exact original interactive desktop");
            WallpaperIntent intent{original.object_id, desktop, 1, operation, target, true};
            Bytes intent_data;
            if (!encode_control_cleanup_wallpaper_intent(intent, intent_data, error)) return false;
            Bytes preparation{'C','W','O','1'};
            text(preparation, key.first); number(preparation, source.id);
            preparation.insert(preparation.end(), source_digest.begin(), source_digest.end());
            preparation.insert(preparation.end(), original.digest.begin(), original.digest.end());
            number(preparation, static_cast<uint8_t>(operation), 1); hash(preparation, intent_data);
            uint64_t operation_id = 0;
            {
                std::lock_guard guard(resources_mutex_);
                while (next_resource_ == resource_id || std::any_of(owner->resources.begin(), owner->resources.end(),
                    [&](const auto& resource) { return resource.id == next_resource_; })) {
                    if (next_resource_ == UINT64_MAX) return fail(error, "Wallpaper successor resource ID space is exhausted");
                    ++next_resource_;
                }
                if (next_resource_ == UINT64_MAX) return fail(error, "Wallpaper successor resource ID space is exhausted");
                operation_id = next_resource_++;
            }
            if (!journal_->prepare_with_cleanup(this->owner().session_id, operation_id,
                ControlCleanupResourceKind::Wallpaper, preparation, 3, error) ||
                !journal_->retire(this->owner().session_id, operation_id, error) ||
                !journal_->cleanup_intent(this->owner().session_id, operation_id, 1, intent_data, error)) return false;

            WallpaperDesktopContext before_call;
            if (!current_desktop(before_call) || before_call != desktop) {
                // The intent is durable but the API was not called. Preserve
                // that fact; a later adjudication can query the desktop again.
                if (!journal_->effect_not_submitted(this->owner().session_id, operation_id, 1, intent_data, error)) return false;
                Bytes terminal{'C','W','O','N','1'}; hash(terminal, preparation); hash(terminal, intent_data);
                if (!journal_->verify(this->owner().session_id, operation_id, terminal, error)) return false;
                operation_ids.push_back(operation_id); operation_proofs.push_back(std::move(terminal));
                return fail(error, "Wallpaper successor desktop changed after durable intent; API was not submitted");
            }
            if (!current(security, now, error)) return false;
            WallpaperApiReturn raw;
            try { raw = api ? api(intent) : invoke_wallpaper_api(intent); }
            catch (...) { return fail(error, "Wallpaper successor API result is unknown and remains pending"); }
            observed = {1, operation, raw.value, raw.last_error, std::move(raw.current)};
            Bytes result_data;
            if (!encode_control_cleanup_wallpaper_result(observed, result_data, error) ||
                !journal_->effect_result(this->owner().session_id, operation_id, 1, result_data, error)) return false;
            Bytes terminal{'C','W','O','E','1'}; hash(terminal, preparation); hash(terminal, intent_data); hash(terminal, result_data);
            if (!journal_->verify(this->owner().session_id, operation_id, terminal, error)) return false;
            operation_ids.push_back(operation_id); operation_proofs.push_back(std::move(terminal));
            durable_operation_ids.push_back(operation_id); durable_operation_proofs.push_back(operation_proofs.back());
            operation_apis.push_back(operation);
            operation_results.push_back(observed);
            return true;
        };

        if (!original.removal_submitted) {
            if (!operation_ids.empty()) { all_attempts_recorded = false; continue; }
        } else {
            if (operation_ids.empty()) {
                WallpaperResult query;
                if (!execute(WallpaperApi::QueryCurrent, {}, query)) { all_attempts_recorded = false; continue; }
            }
            if (operation_ids.size() == 1) {
                const auto& first_query = operation_results[0];
                if (operation_apis[0] != WallpaperApi::QueryCurrent || !first_query.return_value) {
                    all_attempts_recorded = false; continue;
                }
                if (first_query.current == original.baseline) outcome = 1;
                else if (!first_query.current.empty()) outcome = 2;
                else {
                    WallpaperResult restored;
                    if (!execute(WallpaperApi::Restore, original.baseline, restored)) { all_attempts_recorded = false; continue; }
                }
            }
            if (operation_ids.size() == 2) {
                const auto& first_query = operation_results[0];
                if (operation_apis[0] != WallpaperApi::QueryCurrent || !first_query.return_value || !first_query.current.empty() ||
                    operation_apis[1] != WallpaperApi::Restore) {
                    all_attempts_recorded = false; continue;
                }
                WallpaperResult verification;
                if (!execute(WallpaperApi::QueryCurrent, {}, verification)) { all_attempts_recorded = false; continue; }
            }
            if (operation_ids.size() == 3) {
                const auto& first_query = operation_results[0];
                const auto& verification = operation_results[2];
                if (operation_apis[0] != WallpaperApi::QueryCurrent || !first_query.return_value || !first_query.current.empty() ||
                    operation_apis[1] != WallpaperApi::Restore || operation_apis[2] != WallpaperApi::QueryCurrent ||
                    !verification.return_value) {
                    all_attempts_recorded = false; continue;
                }
                if (verification.current == original.baseline) outcome = 1;
                else if (!verification.current.empty()) outcome = 2;
                else { all_attempts_recorded = false; continue; }
            }
        }

        Bytes preparation{'C','W','P','3'};
        text(preparation, key.first); number(preparation, source.id);
        preparation.insert(preparation.end(), source_digest.begin(), source_digest.end());
        preparation.insert(preparation.end(), original.digest.begin(), original.digest.end());
        number(preparation, exit.size(), 4); preparation.insert(preparation.end(), exit.begin(), exit.end());
        number(preparation, outcome, 1); number(preparation, durable_operation_ids.size(), 1);
        for (size_t index = 0; index < durable_operation_ids.size(); ++index) {
            number(preparation, durable_operation_ids[index]); hash(preparation, durable_operation_proofs[index]);
        }
        Bytes terminal{'C','W','E','3'}; hash(terminal, preparation);
        auto participant = [&]() -> std::optional<ControlCleanupResource> {
            for (const auto& session : journal_->sessions()) if (session.context == this->owner())
                for (const auto& resource : session.resources) if (resource.id == participant_id) return resource;
            return std::nullopt;
        }();
        if (participant && participant->prepared != preparation)
            return fail(error, "Wallpaper baseline participant ID is bound to another source/history/desktop result");
        if (!participant) {
            if (!journal_->prepare_with_cleanup(this->owner().session_id, participant_id,
                ControlCleanupResourceKind::Wallpaper, preparation, 3, error)) return false;
            for (const auto& session : journal_->sessions()) if (session.context == this->owner())
                for (const auto& resource : session.resources) if (resource.id == participant_id) participant = resource;
        }
        if (!participant) return fail(error, "Wallpaper baseline participant disappeared after preparation");
        if (participant->disposition == ControlCleanupDisposition::Abandoned ||
            (participant->disposition == ControlCleanupDisposition::Verified && participant->retirement_evidence != terminal))
            return fail(error, "Wallpaper baseline participant conflicts with its exact desktop/API proof");
        if (participant->disposition == ControlCleanupDisposition::Open &&
            !journal_->retire(this->owner().session_id, participant_id, error)) return false;
        if (participant->disposition != ControlCleanupDisposition::Verified &&
            !journal_->verify(this->owner().session_id, participant_id, terminal, error)) return false;
        if (!record_resolved_resource(key.first, source.id, participant_id, key.first, source.id, 18, error)) return false;

        // A lost sequence-2 release result is not rewritten. Once every
        // producer in this fenced lineage is observed exited and the shared
        // baseline has its own replayable successor proof, the process-local
        // lease owner itself can be retired without claiming the decrement ran.
        std::array<uint8_t, 32> baseline_terminal_digest{};
        SHA256(terminal.data(), terminal.size(), baseline_terminal_digest.data());
        for (const auto* lease_session : lineage().sessions()) for (const auto& lease : lease_session->resources) {
            control_cleanup_detail::WallpaperBaselineReference reference;
            const ControlCleanupResource* referenced_baseline = nullptr;
            std::vector<uint8_t> lease_history_digest;
            std::vector<ControlCleanupRecord> lease_records;
            for (const auto& record : lineage().source()->records())
                if (record.session == lease_session->context.session_id && record.operation.resource == lease.id)
                    lease_records.push_back(record.operation);
            if (!control_cleanup_detail::wallpaper_lease_pending_release_exit_source(lease, *lease_session,
                    lease_records, lineage().sessions(), lease_history_digest, reference, referenced_baseline) ||
                !referenced_baseline || reference.context.session_id != key.first || reference.resource_id != source.id)
                continue;
            if (!current(security, now, error)) { all_attempts_recorded = false; continue; }
            std::shared_ptr<const ControlCleanupProducerExit> lease_exit;
            for (const auto& candidate : producer_observation().exits()) if (candidate &&
                candidate->original() == lease_session->context && candidate->matches(lease_session->context)) {
                if (lease_exit) { lease_exit.reset(); break; }
                lease_exit = candidate;
            }
            if (!lease_exit || (lease_exit->outcome() != ControlCleanupProducerExit::Outcome::Exited &&
                lease_exit->outcome() != ControlCleanupProducerExit::Outcome::PidReused &&
                lease_exit->outcome() != ControlCleanupProducerExit::Outcome::Absent)) {
                all_attempts_recorded = false;
                continue;
            }
            auto lease_exit_evidence = lease_exit->evidence();
            if (lease_exit_evidence.size() > 45) lease_exit_evidence.resize(45);
            if (lease_exit_evidence.size() != 45) { all_attempts_recorded = false; continue; }
            const auto lease_state = resource_state(lease);
            std::array<uint8_t, 32> lease_digest{};
            SHA256(lease_state.data(), lease_state.size(), lease_digest.data());
            const auto lease_participant_id = participant_resource_id(lease_session->context.session_id, lease.id, 19);
            Bytes lease_preparation{'C','W','P','4'};
            text(lease_preparation, lease_session->context.session_id); number(lease_preparation, lease.id);
            lease_preparation.insert(lease_preparation.end(), lease_digest.begin(), lease_digest.end());
            lease_preparation.insert(lease_preparation.end(), lease_history_digest.begin(), lease_history_digest.end());
            text(lease_preparation, key.first); number(lease_preparation, source.id); number(lease_preparation, participant_id);
            lease_preparation.insert(lease_preparation.end(), baseline_terminal_digest.begin(), baseline_terminal_digest.end());
            number(lease_preparation, lease_exit_evidence.size(), 4);
            lease_preparation.insert(lease_preparation.end(), lease_exit_evidence.begin(), lease_exit_evidence.end());
            Bytes lease_terminal{'C','W','E','4'}; hash(lease_terminal, lease_preparation);
            auto lease_participant = [&]() -> std::optional<ControlCleanupResource> {
                for (const auto& claimant_session : journal_->sessions()) if (claimant_session.context == this->owner())
                    for (const auto& resource : claimant_session.resources) if (resource.id == lease_participant_id) return resource;
                return std::nullopt;
            }();
            if (lease_participant && lease_participant->prepared != lease_preparation)
                return fail(error, "unknown Wallpaper release participant conflicts with its exact baseline/source/exit proof");
            if (!lease_participant) {
                if (!journal_->prepare_with_cleanup(this->owner().session_id, lease_participant_id,
                    ControlCleanupResourceKind::Wallpaper, lease_preparation, 3, error)) return false;
                for (const auto& claimant_session : journal_->sessions()) if (claimant_session.context == this->owner())
                    for (const auto& resource : claimant_session.resources) if (resource.id == lease_participant_id) lease_participant = resource;
            }
            if (!lease_participant || lease_participant->disposition == ControlCleanupDisposition::Abandoned ||
                (lease_participant->disposition == ControlCleanupDisposition::Verified &&
                 lease_participant->retirement_evidence != lease_terminal))
                return fail(error, "unknown Wallpaper release participant has no matching durable proof");
            if (lease_participant->disposition == ControlCleanupDisposition::Open &&
                !journal_->retire(this->owner().session_id, lease_participant_id, error)) return false;
            if (lease_participant->disposition != ControlCleanupDisposition::Verified &&
                !journal_->verify(this->owner().session_id, lease_participant_id, lease_terminal, error)) return false;
            if (!record_resolved_resource(lease_session->context.session_id, lease.id, lease_participant_id,
                    lease_session->context.session_id, lease.id, 19, error)) return false;
        }
        attempt.complete();
    }
    const bool exit_participants = record_exit_only_resources(error);
    if (!exit_participants || !all_attempts_recorded) return false;
    return true;
}
bool ControlCleanupAdjudicationClaim::record_exit_only_resources(std::string* error) {
    if (error) error->clear();
    if (!journal_ || !journal_->adjudication_claim_current(*this))
        return fail(error, "producer-exit recovery needs the current adjudication fence");
    const auto& sealed_records = lineage().source()->records();
    for (const auto* session : lineage().sessions()) for (const auto& source : session->resources) {
        const bool zero_effect_source = control_cleanup_detail::zero_effect_exit_source(source);
        const bool explicit_not_submitted = control_cleanup_detail::persisted_first_effect_not_submitted_exit_source(source, *session);
        const bool wallpaper_lease_never_acquired = control_cleanup_detail::wallpaper_lease_never_acquired_exit_source(
            source, *session, lineage().sessions());
        const bool wallpaper_lease_acquired = control_cleanup_detail::wallpaper_lease_acquired_exit_source(
            source, *session, lineage().sessions());
        std::vector<ControlCleanupRecord> wallpaper_history;
        std::vector<uint8_t> wallpaper_history_digest;
        bool wallpaper_lease_released = false;
        if (source.kind == ControlCleanupResourceKind::Wallpaper && source.prepared.size() >= 4 &&
            std::equal(source.prepared.begin(), source.prepared.begin() + 4, "CWS1")) {
            for (const auto& record : sealed_records) if (record.session == session->context.session_id &&
                record.operation.resource == source.id) {
                if (wallpaper_history.size() == 7) break;
                wallpaper_history.push_back(record.operation);
            }
            wallpaper_lease_released = control_cleanup_detail::wallpaper_lease_released_exit_source(
                source, *session, wallpaper_history, lineage().sessions(), wallpaper_history_digest);
        }
        const bool no_effect_state = !source.effect_pending && !source.effect_not_submitted && !source.effect_sequence &&
            source.effect_intent.empty() && source.effect_result.empty() && source.retirement_evidence.empty() &&
            source.disposition != ControlCleanupDisposition::Verified && source.disposition != ControlCleanupDisposition::Abandoned;
        const bool transport = source.kind == ControlCleanupResourceKind::Transport && no_effect_state &&
            source.prepared == Bytes{'C','T','S','1'};
        if (!transport && !zero_effect_source && !explicit_not_submitted && !wallpaper_lease_never_acquired &&
            !wallpaper_lease_acquired && !wallpaper_lease_released) continue;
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
        const uint8_t role = transport ? uint8_t{14} : (wallpaper_lease_acquired || wallpaper_lease_released) ? uint8_t{17} : uint8_t{15};
        Bytes preparation = transport ? Bytes{'C','T','P','1'} :
            wallpaper_lease_released ? Bytes{'C','W','P','2'} : wallpaper_lease_acquired ? Bytes{'C','W','P','1'} : Bytes{'C','N','P','1'};
        text(preparation, session->context.session_id); number(preparation, source.id);
        hash(preparation, resource_state(source));
        if (wallpaper_lease_released) preparation.insert(preparation.end(), wallpaper_history_digest.begin(), wallpaper_history_digest.end());
        number(preparation, exit.size(), 4); preparation.insert(preparation.end(), exit.begin(), exit.end());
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
        Bytes terminal = transport ? Bytes{'C','T','E','1'} :
            wallpaper_lease_released ? Bytes{'C','W','E','2'} : wallpaper_lease_acquired ? Bytes{'C','W','E','1'} : Bytes{'C','N','E','1'};
        hash(terminal, preparation);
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

    // A CSI1 application scope is only terminal when every same-session child
    // has its own replayable terminal proof. Producer exit alone cannot drain
    // a scope or bless an unresolved child effect.
    for (const auto* session : lineage().sessions()) for (const auto& parent : session->resources) {
        if (!control_cleanup_detail::application_scope_exit_source(parent)) continue;
        std::shared_ptr<const ControlCleanupProducerExit> observed;
        for (const auto& exit : producer_observation().exits()) if (exit &&
            exit->original() == session->context && exit->matches(session->context)) {
            if (observed) { observed.reset(); break; }
            observed = exit;
        }
        if (!observed || (observed->outcome() != ControlCleanupProducerExit::Outcome::Exited &&
            observed->outcome() != ControlCleanupProducerExit::Outcome::PidReused &&
            observed->outcome() != ControlCleanupProducerExit::Outcome::Absent)) continue;
        auto exit = observed->evidence(); if (exit.size() > 45) exit.resize(45);
        if (exit.size() != 45) continue;

        std::vector<control_cleanup_detail::ApplicationScopeExitChildProof> children;
        bool settled = true;
        for (const auto& child : session->resources) {
            if (child.id == parent.id || child.kind != parent.kind) continue;
            control_cleanup_detail::ApplicationScopeExitChildProof proof;
            proof.resource = &child;
            if (child.disposition == ControlCleanupDisposition::Verified && !child.effect_pending &&
                !child.retirement_evidence.empty()) {
                proof.terminal_proof = child.retirement_evidence;
            } else {
                std::lock_guard lock(resources_mutex_);
                const auto resolution = resolved_resources_.find({session->context.session_id, child.id});
                if (resolution == resolved_resources_.end() || resolution->second.proof.empty()) {
                    settled = false; break;
                }
                proof.participant_session = resolution->second.participant_session;
                proof.participant_resource = resolution->second.participant_resource;
                proof.binding_session = resolution->second.binding_session;
                proof.binding_resource = resolution->second.binding_resource;
                proof.role = resolution->second.role;
                proof.terminal_proof = resolution->second.proof;
            }
            children.push_back(std::move(proof));
        }
        if (!settled) continue;
        std::sort(children.begin(), children.end(), [](const auto& left, const auto& right) {
            return left.resource->id < right.resource->id;
        });

        Bytes preparation;
        if (!control_cleanup_detail::encode_application_scope_exit_preparation(
                session->context.session_id, parent, children, exit, preparation)) continue;
        constexpr uint8_t role = 16;
        const auto participant_id = participant_resource_id(session->context.session_id, parent.id, role);
        auto participant = [&]() -> std::optional<ControlCleanupResource> {
            for (const auto& owner : journal_->sessions()) if (owner.context == this->owner())
                for (const auto& resource : owner.resources) if (resource.id == participant_id) return resource;
            return std::nullopt;
        }();
        if (participant && participant->prepared != preparation)
            return fail(error, "application-scope participant is bound to a different child inventory or producer exit");
        if (!participant) {
            if (!journal_->prepare_with_cleanup(this->owner().session_id, participant_id, parent.kind,
                preparation, 3, error)) return fail(error, "cannot persist application-scope exit participant");
            for (const auto& owner : journal_->sessions()) if (owner.context == this->owner())
                for (const auto& resource : owner.resources) if (resource.id == participant_id) participant = resource;
        }
        if (!participant) return fail(error, "application-scope participant disappeared after preparation");
        const auto terminal = control_cleanup_detail::application_scope_exit_terminal(preparation);
        if (participant->disposition == ControlCleanupDisposition::Abandoned ||
            (participant->disposition == ControlCleanupDisposition::Verified && participant->retirement_evidence != terminal))
            return fail(error, "application-scope participant conflicts with its exact child inventory or exit evidence");
        if (participant->disposition == ControlCleanupDisposition::Open &&
            !journal_->retire(this->owner().session_id, participant_id, error)) return false;
        if (participant->disposition != ControlCleanupDisposition::Verified &&
            !journal_->verify(this->owner().session_id, participant_id, terminal, error)) return false;
        if (!record_resolved_resource(session->context.session_id, parent.id, participant_id,
            session->context.session_id, parent.id, role, error)) return false;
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
