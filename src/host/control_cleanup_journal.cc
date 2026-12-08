#define NOMINMAX
#include "chast/control_cleanup_journal.h"
#include "chast/machine_state_security.h"
#include "chast/security.h"
#include "chast/control_cleanup_receive_recovery.h"
#include "chast/control_cleanup_receive_resume.h"
#include "chast/control_cleanup_receive.h"
#include "chast/control_cleanup_adjudication.h"
#include "chast/host_security.h"
#include "win/machine_state_file_store.h"
#include <openssl/sha.h>
#include <windows.h>
#include <sddl.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace chast {
namespace {
constexpr size_t kMaxPayload = 32768, kMaxRecord = 65536;
constexpr wchar_t kPrefix[] = L"cleanup-";
constexpr wchar_t kLock[] = L".cleanup-writer.lock";
using Bytes = std::vector<uint8_t>;
using Digest = std::array<uint8_t, 32>;
using Op = ControlCleanupRecordKind;
bool claim_op(Op op) { return op == Op::ReceiveRecoveryClaim || op == Op::ReceiveResumeClaim || op == Op::ReceiveRestartClaim || op == Op::AdjudicationClaim; }

bool fail(std::string* error, const std::string& message) {
    if (error) *error = message;
    return false;
}
bool win_fail(std::string* error, const char* message) {
    return fail(error, std::string(message) + " (Windows error " + std::to_string(GetLastError()) + ")");
}
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE h) : value(h) {}
    ~Handle() { if (value != INVALID_HANDLE_VALUE && value) CloseHandle(value); }
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) { Handle old(std::exchange(value, std::exchange(other.value, INVALID_HANDLE_VALUE))); }
        return *this;
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    bool valid() const { return value && value != INVALID_HANDLE_VALUE; }
};
bool hex(const std::string& value, size_t length) {
    return value.size() == length && std::all_of(value.begin(), value.end(),
        [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
bool text_ok(const std::string& value, size_t limit, bool empty = false) {
    return value.size() <= limit && (empty || !value.empty()) &&
        value.find('\0') == std::string::npos && (value.empty() ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0) > 0);
}
bool sid_ok(const std::string& value) {
    if (value.empty() || value.size() > 184 || !std::all_of(value.begin(), value.end(),
        [](char c) { return c == 'S' || c == '-' || (c >= '0' && c <= '9'); })) return false;
    std::wstring wide(value.begin(), value.end());
    PSID sid = nullptr;
    if (!ConvertStringSidToSidW(wide.c_str(), &sid)) return false;
    LPWSTR canonical = nullptr;
    const bool good = ConvertSidToStringSidW(sid, &canonical) && wide == canonical;
    if (canonical) LocalFree(canonical);
    LocalFree(sid);
    return good;
}
bool valid_store(const ControlCleanupStoreIdentity& s) {
    return text_ok(s.host_id, 128) && hex(s.host_fingerprint, 64) && sid_ok(s.owner_sid);
}
bool valid_context(const ControlCleanupContext& c) {
    const bool revision = std::any_of(c.revision.begin(), c.revision.end(), [](uint8_t b) { return b != 0; });
    return valid_store(c.store) && hex(c.runtime_id, 32) && hex(c.session_id, 32) &&
        c.connection_id && c.process_id && c.process_created && text_ok(c.subject, 128, true) &&
        (c.subject.empty() ? !revision && c.policy_serial == 0 : c.policy_serial != 0);
}
void number(Bytes& b, uint64_t n, size_t width = 8) {
    for (size_t i = 0; i != width; ++i) b.push_back(static_cast<uint8_t>(n >> (8 * i)));
}
void blob(Bytes& b, const Bytes& v) { number(b, v.size(), 4); b.insert(b.end(), v.begin(), v.end()); }
void string(Bytes& b, const std::string& v) { number(b, v.size(), 4); b.insert(b.end(), v.begin(), v.end()); }
void context(Bytes& b, const ControlCleanupContext& c) {
    string(b, c.store.host_id); string(b, c.store.host_fingerprint); string(b, c.store.owner_sid);
    string(b, c.runtime_id); string(b, c.session_id); number(b, c.connection_id, 8);
    string(b, c.subject); b.insert(b.end(), c.revision.begin(), c.revision.end());
    number(b, c.policy_serial, 8); number(b, c.os_session_id, 4); number(b, c.process_id, 4);
    number(b, c.process_created, 8);
}
struct Reader {
    const Bytes& b;
    size_t at = 0;
    bool good = true;
    uint64_t number(size_t width) {
        if (!good || width > b.size() - at) { good = false; return 0; }
        uint64_t n = 0;
        for (size_t i = 0; i != width; ++i) n |= static_cast<uint64_t>(b[at++]) << (8 * i);
        return n;
    }
    Bytes bytes(size_t size) {
        if (!good || size > b.size() - at) { good = false; return {}; }
        Bytes result(b.begin() + at, b.begin() + at + size); at += size; return result;
    }
    Bytes blob(size_t limit) {
        const auto size = number(4);
        if (!good || size > limit) { good = false; return {}; }
        return bytes(static_cast<size_t>(size));
    }
    std::string string(size_t limit) { auto v = blob(limit); return {v.begin(), v.end()}; }
    ControlCleanupContext context() {
        ControlCleanupContext c;
        c.store.host_id = string(128); c.store.host_fingerprint = string(64); c.store.owner_sid = string(184);
        c.runtime_id = string(32); c.session_id = string(32); c.connection_id = number(8);
        c.subject = string(128); auto revision = bytes(32);
        if (good) std::copy(revision.begin(), revision.end(), c.revision.begin());
        c.policy_serial = number(8); c.os_session_id = static_cast<uint32_t>(number(4));
        c.process_id = static_cast<uint32_t>(number(4)); c.process_created = number(8); return c;
    }
};
struct Event {
    Op op{};
    ControlCleanupContext begin;
    std::string session;
    uint64_t resource = 0, effect = 0;
    uint64_t credits = 0;
    ControlCleanupResourceKind kind{};
    Bytes data;
    uint64_t original_file = 0, original_sidecar = 0, claim_resource = 0, expected_sequence = 0;
    Digest expected_head{};
    std::string predecessor;
    Bytes predecessor_terminal;
    Bytes predecessor_preparation;
    std::vector<std::string> source_sessions;
};
Bytes encode(const Event& e) {
    Bytes b; number(b, static_cast<uint8_t>(e.op), 1);
    if (e.op == Op::Begin) { context(b, e.begin); return b; }
    if (e.op == Op::AdjudicationClaim) {
        context(b, e.begin); string(b, e.session); string(b, e.predecessor);
        number(b, e.claim_resource, 8); number(b, e.expected_sequence, 8);
        b.insert(b.end(), e.expected_head.begin(), e.expected_head.end()); number(b, e.credits, 8); blob(b, e.data);
        number(b, e.source_sessions.size(), 4); for (const auto& id : e.source_sessions) string(b, id);
        return b;
    }
    if (e.op == Op::AdjudicationFinalize) {
        string(b, e.session); blob(b, e.data); return b;
    }
    if (claim_op(e.op)) {
        context(b, e.begin); string(b, e.session); number(b, e.resource, 8); number(b, e.original_file, 8);
        number(b, e.original_sidecar, 8); number(b, e.claim_resource, 8); number(b, e.expected_sequence, 8);
        b.insert(b.end(), e.expected_head.begin(), e.expected_head.end()); number(b, e.credits, 8); blob(b, e.data);
        if (e.op == Op::ReceiveResumeClaim) { string(b, e.predecessor); blob(b, e.predecessor_terminal); }
        if (e.op == Op::ReceiveRestartClaim) { string(b, e.predecessor); blob(b, e.predecessor_preparation); }
        return b;
    }
    string(b, e.session);
    if (e.op == Op::End) return b;
    number(b, e.resource, 8);
    if (e.op == Op::Prepare || e.op == Op::PrepareCleanup) number(b, static_cast<uint8_t>(e.kind), 1);
    if (e.op == Op::PrepareCleanup || e.op == Op::ReserveCleanup) number(b, e.credits, 8);
    if (e.op == Op::Intent || e.op == Op::Result || e.op == Op::CleanupIntent || e.op == Op::NotSubmitted) number(b, e.effect, 8);
    if (e.op != Op::Retire) blob(b, e.data);
    return b;
}
bool decode(const Bytes& b, Event& e) {
    Reader r{b}; e.op = static_cast<Op>(r.number(1));
    if (e.op < Op::Begin || e.op > Op::AdjudicationFinalize) return false;
    if (e.op == Op::Begin) e.begin = r.context();
    else if (e.op == Op::AdjudicationClaim) {
        e.begin = r.context(); e.session = r.string(32); e.predecessor = r.string(32);
        e.claim_resource = r.number(8); e.expected_sequence = r.number(8);
        const auto head = r.bytes(32); if (r.good) std::copy(head.begin(), head.end(), e.expected_head.begin());
        e.credits = r.number(8); e.data = r.blob(kMaxPayload); const auto count = r.number(4);
        if (!count || count > 1024) return false;
        for (size_t n = 0; n < count; ++n) e.source_sessions.push_back(r.string(32));
    }
    else if (e.op == Op::AdjudicationFinalize) {
        e.session = r.string(32); e.data = r.blob(kMaxPayload);
    }
    else if (claim_op(e.op)) {
        e.begin = r.context(); e.session = r.string(32); e.resource = r.number(8); e.original_file = r.number(8);
        e.original_sidecar = r.number(8); e.claim_resource = r.number(8); e.expected_sequence = r.number(8);
        const auto head = r.bytes(32); if (r.good) std::copy(head.begin(), head.end(), e.expected_head.begin());
        e.credits = r.number(8); e.data = r.blob(kMaxPayload);
        if (e.op == Op::ReceiveResumeClaim) { e.predecessor = r.string(32); e.predecessor_terminal = r.blob(kMaxPayload); }
        if (e.op == Op::ReceiveRestartClaim) { e.predecessor = r.string(32); e.predecessor_preparation = r.blob(kMaxPayload); }
    }
    else {
        e.session = r.string(32);
        if (e.op != Op::End) {
            e.resource = r.number(8);
            if (e.op == Op::Prepare || e.op == Op::PrepareCleanup) e.kind = static_cast<ControlCleanupResourceKind>(r.number(1));
            if (e.op == Op::PrepareCleanup || e.op == Op::ReserveCleanup) e.credits = r.number(8);
            if (e.op == Op::Intent || e.op == Op::Result || e.op == Op::CleanupIntent || e.op == Op::NotSubmitted) e.effect = r.number(8);
            if (e.op != Op::Retire) e.data = r.blob(kMaxPayload);
        }
    }
    return r.good && r.at == b.size() && encode(e) == b;
}
using Sessions = std::map<std::string, ControlCleanupSession>;
struct ResolutionCertificate {
    std::string source_session, participant_session, binding_session;
    uint64_t source_resource = 0, participant_resource = 0, binding_resource = 0;
    uint8_t role = 0;
    Digest participant_digest{};
};
Bytes encode_resolution_certificate(const ResolutionCertificate& certificate) {
    Bytes data{'C','J','R','1'};
    string(data, certificate.source_session); number(data, certificate.source_resource, 8);
    string(data, certificate.participant_session); number(data, certificate.participant_resource, 8);
    string(data, certificate.binding_session); number(data, certificate.binding_resource, 8);
    number(data, certificate.role, 1); data.insert(data.end(), certificate.participant_digest.begin(), certificate.participant_digest.end());
    return data;
}
bool decode_resolution_certificate(const Bytes& data, ResolutionCertificate& certificate) {
    if (data.size() < 4 || !std::equal(data.begin(), data.begin() + 4, "CJR1")) return false;
    Reader r{data}; (void)r.bytes(4);
    certificate.source_session = r.string(32); certificate.source_resource = r.number(8);
    certificate.participant_session = r.string(32); certificate.participant_resource = r.number(8);
    certificate.binding_session = r.string(32); certificate.binding_resource = r.number(8);
    certificate.role = static_cast<uint8_t>(r.number(1));
    const auto digest = r.bytes(32);
    if (r.good) std::copy(digest.begin(), digest.end(), certificate.participant_digest.begin());
    return r.good && r.at == data.size() && encode_resolution_certificate(certificate) == data &&
        hex(certificate.source_session, 32) && hex(certificate.participant_session, 32) &&
        hex(certificate.binding_session, 32) && certificate.source_resource && certificate.participant_resource &&
        certificate.binding_resource && certificate.role;
}
Bytes certificate_resource_state(const ControlCleanupResource& resource) {
    Bytes state{'C','J','S','1'}; number(state, resource.id); number(state, static_cast<uint8_t>(resource.kind), 1);
    number(state, static_cast<uint8_t>(resource.disposition), 1); number(state, resource.effect_pending, 1);
    number(state, resource.effect_not_submitted, 1); number(state, resource.effect_sequence);
    number(state, resource.cleanup_records_remaining); blob(state, resource.prepared); blob(state, resource.effect_intent);
    blob(state, resource.effect_result); blob(state, resource.retirement_evidence); string(state, resource.recovery_session);
    return state;
}
bool valid_exit_observation(const Bytes& evidence, const ControlCleanupContext& original) {
    if (evidence.size() != 45 || !std::equal(evidence.begin(), evidence.begin() + 4, "CPE1") ||
        evidence[4] < 1 || evidence[4] > 3) return false;
    Reader r{evidence}; (void)r.bytes(5);
    const auto pid = static_cast<uint32_t>(r.number(4)); const auto created = r.number(8);
    const auto session = static_cast<uint32_t>(r.number(4)); const auto status = static_cast<uint32_t>(r.number(4));
    const auto queried_created = r.number(8), queried_exited = r.number(8);
    const auto wait = static_cast<uint32_t>(r.number(4));
    if (!r.good || r.at != evidence.size() || pid != original.process_id || created != original.process_created ||
        session != original.os_session_id) return false;
    if (evidence[4] == 1) return status == 0 && queried_created == original.process_created && queried_exited && wait == 0;
    if (evidence[4] == 2) return status == 0 && queried_created && queried_created != original.process_created && wait == UINT32_MAX;
    return status == UINT32_C(0xc000000b) && !queried_created && !queried_exited && wait == UINT32_MAX;
}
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
bool adjudication_finalization_proof(const Sessions& all, const std::string& claimant,
    Bytes& proof, std::string* error) {
    proof.clear();
    const auto owner = all.find(claimant);
    if (owner == all.end() || owner->second.ended || !owner->second.adjudication_session.empty() ||
        owner->second.recovery_root.empty())
        return fail(error, "finalization needs the active whole-transaction adjudication owner");
    const auto root = owner->second.recovery_root;
    const auto original = all.find(root);
    if (original == all.end() || original->second.adjudication_session != claimant || !original->second.recovery_root.empty())
        return fail(error, "finalization source root is absent or fenced by another adjudicator");
    const auto claim_resource = std::find_if(owner->second.resources.begin(), owner->second.resources.end(),
        [](const auto& resource) { return resource.id == ControlCleanupAdjudicationClaim::resource_id; });
    if (claim_resource == owner->second.resources.end() || claim_resource->prepared.size() < 4 ||
        !std::equal(claim_resource->prepared.begin(), claim_resource->prepared.begin() + 4, "CJA1") ||
        claim_resource->disposition != ControlCleanupDisposition::Open || claim_resource->effect_pending ||
        claim_resource->effect_sequence || claim_resource->effect_not_submitted ||
        !claim_resource->effect_intent.empty() || !claim_resource->effect_result.empty() ||
        !claim_resource->retirement_evidence.empty())
        return fail(error, "finalization has no untouched current adjudication claim participant");

    std::vector<const ControlCleanupSession*> scope;
    for (const auto& [id, session] : all) {
        if (id != root && session.recovery_root != root) continue;
        if (session.context.store != original->second.context.store || session.context.subject != original->second.context.subject ||
            (id == claimant ? !session.adjudication_session.empty() : session.adjudication_session != claimant))
            return fail(error, "finalization lineage has an omitted, foreign or differently fenced session");
        scope.push_back(&session);
    }
    if (scope.empty() || std::none_of(scope.begin(), scope.end(), [claimant](const auto* session) {
            return session->context.session_id == claimant;
        })) return fail(error, "finalization lineage omits its current adjudication participant");
    for (const auto& [id, session] : all) if (session.adjudication_session == claimant &&
        std::none_of(scope.begin(), scope.end(), [&](const auto* item) { return item->context.session_id == id; }))
        return fail(error, "finalization fence includes a session outside the sealed transaction lineage");

    std::map<std::pair<std::string, uint64_t>, bool> resolutions;
    for (const auto* session : scope) for (const auto& resource : session->resources) {
        if (!resource.prepared.empty() && resource.prepared.size() >= 4 &&
            std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CJR1")) {
            ResolutionCertificate certificate;
            if (resource.disposition != ControlCleanupDisposition::Verified || resource.effect_pending ||
                resource.prepared != resource.retirement_evidence || !decode_resolution_certificate(resource.prepared, certificate) ||
                resource.id != ControlCleanupAdjudicationClaim::participant_resource_id(
                    certificate.source_session, certificate.source_resource, 13))
                return fail(error, "source resolution certificate is malformed or not independently terminal");
            const auto source_session = all.find(certificate.source_session);
            const auto binding_session = all.find(certificate.binding_session);
            const auto participant_session = all.find(certificate.participant_session);
            if (source_session == all.end() || binding_session == all.end() || participant_session == all.end() ||
                std::none_of(scope.begin(), scope.end(), [&](const auto* item) { return item->context.session_id == certificate.source_session; }) ||
                std::none_of(scope.begin(), scope.end(), [&](const auto* item) { return item->context.session_id == certificate.binding_session; }) ||
                std::none_of(scope.begin(), scope.end(), [&](const auto* item) { return item->context.session_id == certificate.participant_session; }))
                return fail(error, "source resolution certificate points outside the adjudicated lineage");
            const auto source = std::find_if(source_session->second.resources.begin(), source_session->second.resources.end(),
                [&](const auto& item) { return item.id == certificate.source_resource; });
            const auto binding = std::find_if(binding_session->second.resources.begin(), binding_session->second.resources.end(),
                [&](const auto& item) { return item.id == certificate.binding_resource; });
            const auto participant = std::find_if(participant_session->second.resources.begin(), participant_session->second.resources.end(),
                [&](const auto& item) { return item.id == certificate.participant_resource; });
            if (source == source_session->second.resources.end() || binding == binding_session->second.resources.end() ||
                participant == participant_session->second.resources.end() || source->disposition == ControlCleanupDisposition::Abandoned ||
                participant->disposition != ControlCleanupDisposition::Verified || participant->effect_pending ||
                participant->retirement_evidence.empty() || participant->kind != source->kind ||
                ControlCleanupAdjudicationClaim::participant_resource_id(certificate.binding_session,
                    certificate.binding_resource, certificate.role) != certificate.participant_resource)
                return fail(error, "source resolution certificate does not match its exact terminal participant and source binding");
            Digest participant_digest{};
            SHA256(participant->retirement_evidence.data(), participant->retirement_evidence.size(), participant_digest.data());
            if (participant_digest != certificate.participant_digest)
                return fail(error, "source resolution certificate participant proof digest changed");
            const auto has_tag = [](const Bytes& bytes, const char* value) {
                return bytes.size() >= 4 && std::equal(bytes.begin(), bytes.begin() + 4, value);
            };
            const bool no_effect_source = !source->effect_pending && !source->effect_not_submitted && !source->effect_sequence &&
                source->effect_intent.empty() && source->effect_result.empty() && source->retirement_evidence.empty() &&
                source->disposition != ControlCleanupDisposition::Verified && source->disposition != ControlCleanupDisposition::Abandoned;
            const bool input_placeholder = source->kind == ControlCleanupResourceKind::Input &&
                (source->prepared == Bytes{'C','I','P','1'} || source->prepared == Bytes{'C','I','P','2'});
            const bool application_placeholder = application_resource_kind(source->kind) && source->prepared.size() == 5 &&
                std::equal(source->prepared.begin(), source->prepared.begin() + 4, "CSP1") &&
                source->prepared[4] == static_cast<uint8_t>(source->kind);
            if (certificate.role == 14) {
                Reader transport{participant->prepared}; (void)transport.bytes(4);
                const auto source_id = transport.string(32); const auto source_resource_id = transport.number(8);
                const auto source_digest = transport.bytes(32); const auto exit = transport.blob(128);
                Bytes actual_source_digest{};
                const auto source_state = certificate_resource_state(*source);
                Digest calculated{}; SHA256(source_state.data(), source_state.size(), calculated.data());
                actual_source_digest.assign(calculated.begin(), calculated.end());
                Bytes expected_terminal{'C','T','E','1'}; Digest preparation_digest{};
                SHA256(participant->prepared.data(), participant->prepared.size(), preparation_digest.data());
                expected_terminal.insert(expected_terminal.end(), preparation_digest.begin(), preparation_digest.end());
                if (!std::equal(participant->prepared.begin(), participant->prepared.begin() + 4, "CTP1") ||
                    !transport.good || transport.at != participant->prepared.size() || source_id != certificate.source_session ||
                    source_resource_id != certificate.source_resource || source_digest != actual_source_digest ||
                    !valid_exit_observation(exit, source_session->second.context) ||
                    participant->retirement_evidence != expected_terminal || certificate.binding_session != certificate.source_session ||
                    certificate.binding_resource != certificate.source_resource || !has_tag(source->prepared, "CTS1"))
                    return fail(error, "transport exit certificate does not match the exact source process and released owner");
            }
            if (certificate.role == 15) {
                Reader never_submitted{participant->prepared}; (void)never_submitted.bytes(4);
                const auto source_id = never_submitted.string(32); const auto source_resource_id = never_submitted.number(8);
                const auto source_digest = never_submitted.bytes(32); const auto exit = never_submitted.blob(128);
                const auto source_state = certificate_resource_state(*source);
                Digest calculated{}; SHA256(source_state.data(), source_state.size(), calculated.data());
                Bytes expected_preparation{'C','N','P','1'}; string(expected_preparation, certificate.source_session);
                number(expected_preparation, certificate.source_resource);
                expected_preparation.insert(expected_preparation.end(), calculated.begin(), calculated.end());
                number(expected_preparation, exit.size(), 4); expected_preparation.insert(expected_preparation.end(), exit.begin(), exit.end());
                Digest preparation_digest{}; SHA256(participant->prepared.data(), participant->prepared.size(), preparation_digest.data());
                Bytes expected_terminal{'C','N','E','1'}; expected_terminal.insert(expected_terminal.end(), preparation_digest.begin(), preparation_digest.end());
                if (!never_submitted.good || never_submitted.at != participant->prepared.size() ||
                    !std::equal(participant->prepared.begin(), participant->prepared.begin() + 4, "CNP1") ||
                    source_id != certificate.source_session || source_resource_id != certificate.source_resource ||
                    source_digest != Bytes(calculated.begin(), calculated.end()) || !valid_exit_observation(exit, source_session->second.context) ||
                    participant->prepared != expected_preparation || participant->retirement_evidence != expected_terminal ||
                    certificate.binding_session != certificate.source_session || certificate.binding_resource != certificate.source_resource ||
                    !no_effect_source || (!input_placeholder && !application_placeholder))
                    return fail(error, "never-submitted certificate does not match an untouched supported source and exact producer exit");
            }
            const bool source_role_matches = certificate.role == 1 ?
                    source->kind == ControlCleanupResourceKind::ClipboardStaging &&
                        (has_tag(source->prepared, "CFO4") || has_tag(source->prepared, "CFO5")) :
                certificate.role == 2 ? source->kind == ControlCleanupResourceKind::ClipboardStaging &&
                    source->prepared.size() >= 4 && std::equal(source->prepared.begin(), source->prepared.begin() + 3, "CDA") :
                certificate.role == 3 ? source->kind == ControlCleanupResourceKind::ClipboardStaging && has_tag(source->prepared, "CRP2") :
                certificate.role == 4 ? source->kind == ControlCleanupResourceKind::ClipboardStaging && has_tag(source->prepared, "CBP1") :
                certificate.role == 5 ? source->kind == ControlCleanupResourceKind::ClipboardStaging && has_tag(source->prepared, "CLP1") :
                certificate.role == 12 ? source->kind == ControlCleanupResourceKind::FileSource &&
                    binding->kind == ControlCleanupResourceKind::FileSource && has_tag(binding->prepared, "CFO6") :
                certificate.role == 14 ? source->kind == ControlCleanupResourceKind::Transport &&
                    binding->kind == ControlCleanupResourceKind::Transport && has_tag(source->prepared, "CTS1") :
                certificate.role == 15 ? (input_placeholder || application_placeholder) && no_effect_source : false;
            if (!source_role_matches) return fail(error, "source resolution certificate role does not match its exact resource preparation");
            resolutions[{certificate.source_session, certificate.source_resource}] = true;
        }
    }
    for (const auto* session : scope) {
        for (const auto& resource : session->resources) {
            const bool prior_adjudication_claim = session->context.session_id != root &&
                resource.id == ControlCleanupAdjudicationClaim::resource_id && resource.prepared.size() >= 4 &&
                std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CJA1");
            if (resource.disposition == ControlCleanupDisposition::Verified) {
                if (resource.effect_pending || resource.retirement_evidence.empty())
                    return fail(error, "verified finalization participant retains an unresolved effect or empty proof");
                continue;
            }
            const bool current_adjudication_claim = session->context.session_id == claimant &&
                resource.id == ControlCleanupAdjudicationClaim::resource_id && resource.prepared.size() >= 4 &&
                std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CJA1");
            if (prior_adjudication_claim || current_adjudication_claim) {
                if (resource.disposition != ControlCleanupDisposition::Open || resource.effect_pending || resource.effect_sequence ||
                    resource.effect_not_submitted || !resource.effect_intent.empty() || !resource.effect_result.empty() ||
                    !resource.retirement_evidence.empty())
                    return fail(error, "an earlier adjudication claim has an unresolved non-claim effect");
                continue;
            }
            if (resource.disposition == ControlCleanupDisposition::Abandoned ||
                !resolutions.contains({session->context.session_id, resource.id}))
                return fail(error, "finalization is blocked by an unknown or uncertified source resource " +
                    session->context.session_id + ":" + std::to_string(resource.id) + " tag=" +
                    std::string(resource.prepared.begin(), resource.prepared.begin() + std::min<size_t>(4, resource.prepared.size())));
        }
    }

    Bytes inventory{'C','J','I','1'}; string(inventory, root); string(inventory, claimant); number(inventory, scope.size(), 4);
    for (const auto* session : scope) {
        context(inventory, session->context); number(inventory, session->ended, 1);
        string(inventory, session->recovery_root); string(inventory, session->adjudication_session);
        std::vector<const ControlCleanupResource*> resources;
        for (const auto& resource : session->resources) resources.push_back(&resource);
        std::sort(resources.begin(), resources.end(), [](const auto* left, const auto* right) { return left->id < right->id; });
        number(inventory, resources.size(), 4);
        for (const auto* resource : resources) {
            number(inventory, resource->id); number(inventory, static_cast<uint8_t>(resource->kind), 1);
            number(inventory, static_cast<uint8_t>(resource->disposition), 1); number(inventory, resource->effect_pending, 1);
            number(inventory, resource->effect_not_submitted, 1); number(inventory, resource->effect_sequence);
            number(inventory, resource->cleanup_records_remaining); blob(inventory, resource->prepared);
            blob(inventory, resource->effect_intent); blob(inventory, resource->effect_result);
            blob(inventory, resource->retirement_evidence); string(inventory, resource->recovery_session);
        }
    }
    Digest digest{}; SHA256(inventory.data(), inventory.size(), digest.data());
    proof = {'C','J','F','1'}; proof.insert(proof.end(), digest.begin(), digest.end());
    return true;
}
size_t settlement_records(const Sessions& all) {
    size_t count = 0;
    for (const auto& [id, session] : all) {
        if (!session.ended) ++count;
        for (const auto& r : session.resources) {
            if (r.disposition == ControlCleanupDisposition::Open) count += 2;
            if (r.disposition == ControlCleanupDisposition::Retiring) ++count;
            if (r.effect_pending && (r.disposition == ControlCleanupDisposition::Open ||
                r.disposition == ControlCleanupDisposition::Retiring)) ++count;
            if (r.disposition == ControlCleanupDisposition::Open || r.disposition == ControlCleanupDisposition::Retiring)
                count += r.cleanup_records_remaining;
        }
    }
    return count;
}
bool apply(Sessions& all, const ControlCleanupStoreIdentity& expected,
    const ControlCleanupJournalOptions& limits, const Event& e, std::string* error) {
    if (e.op == Op::Begin) {
        if (!valid_context(e.begin) || e.begin.store != expected)
            return fail(error, "cleanup session identity is invalid or belongs to another store");
        if (all.contains(e.begin.session_id) || all.size() >= limits.max_sessions)
            return fail(error, "cleanup session id is reused or the session limit is reached");
        for (const auto& [id, previous] : all) {
            if (previous.context.runtime_id == e.begin.runtime_id && previous.context.connection_id == e.begin.connection_id)
                return fail(error, "cleanup connection identity was already used in this runtime");
        }
        all.emplace(e.begin.session_id, ControlCleanupSession{e.begin}); return true;
    }
    if (!hex(e.session, 32) || e.data.size() > kMaxPayload) return fail(error, "cleanup event is outside canonical bounds");
    auto found = all.find(e.session);
    if (found == all.end()) return fail(error, "cleanup event has no original session");
    auto& s = found->second;
    if (e.op == Op::AdjudicationClaim) {
        if (!s.recovery_root.empty() || s.context.subject.empty() || e.begin.store != expected || e.begin.subject != s.context.subject ||
            e.claim_resource != ControlCleanupAdjudicationClaim::resource_id || !e.credits || e.predecessor != s.adjudication_session ||
            e.data.size() < 4 || !std::equal(e.data.begin(), e.data.begin() + 4, "CJA1"))
            return fail(error, "adjudication needs the exact original root, predecessor and canonical preparation");
        std::vector<std::string> scope;
        for (const auto& [id, prior] : all) if (id == e.session || prior.recovery_root == e.session) {
            if (prior.context.store != e.begin.store || prior.context.subject != e.begin.subject ||
                prior.context.session_id == e.begin.session_id || prior.context.runtime_id == e.begin.runtime_id ||
                (prior.context.process_id == e.begin.process_id && prior.context.process_created == e.begin.process_created) ||
                prior.adjudication_session != (id == e.predecessor ? std::string{} : e.predecessor))
                return fail(error, "adjudication participant has another account, live owner identity or disposition fence");
            scope.push_back(id);
        }
        if (scope != e.source_sessions || (!e.predecessor.empty() && !std::binary_search(scope.begin(), scope.end(), e.predecessor)))
            return fail(error, "adjudication omits, repeats or substitutes a source participant");
        Event begin; begin.op = Op::Begin; begin.begin = e.begin;
        if (!apply(all, expected, limits, begin, error)) return false;
        Event prepare; prepare.op = Op::PrepareCleanup; prepare.session = e.begin.session_id; prepare.resource = e.claim_resource;
        prepare.kind = ControlCleanupResourceKind::Transport; prepare.credits = e.credits; prepare.data = e.data;
        if (!apply(all, expected, limits, prepare, error)) return false;
        all.at(e.begin.session_id).recovery_root = e.session;
        for (const auto& id : scope) all.at(id).adjudication_session = e.begin.session_id;
        return true;
    }
    if (e.op == Op::AdjudicationFinalize) {
        Bytes expected_proof;
        if (e.resource || !adjudication_finalization_proof(all, e.session, expected_proof, error) || e.data != expected_proof)
            return fail(error, "finalization proof does not match the complete resolved adjudication lineage");
        const auto owner = all.find(e.session);
        if (owner == all.end()) return fail(error, "finalization owner disappeared");
        const auto root = owner->second.recovery_root;
        for (auto& [id, session] : all) {
            if (id != root && session.recovery_root != root) continue;
            for (auto& resource : session.resources) {
                if (resource.disposition == ControlCleanupDisposition::Verified) continue;
                resource.disposition = ControlCleanupDisposition::Verified;
                resource.effect_pending = false;
                resource.cleanup_records_remaining = 0;
                resource.retirement_evidence = expected_proof;
            }
            session.ended = true;
            session.adjudication_session.clear();
        }
        return true;
    }
    if (!s.adjudication_session.empty()) return fail(error, "source session is fenced by its whole-transaction adjudicator");
    if (claim_op(e.op)) {
        if (s.ended || s.context.store != e.begin.store || s.context.subject.empty() || s.context.subject != e.begin.subject ||
            s.context.runtime_id == e.begin.runtime_id || s.context.session_id == e.begin.session_id ||
            (s.context.process_id == e.begin.process_id && s.context.process_created == e.begin.process_created) ||
            !e.resource || !e.original_file || !e.original_sidecar || e.resource == e.original_file || e.resource == e.original_sidecar ||
            e.original_file == e.original_sidecar || e.claim_resource != ControlCleanupReceiveRecoveryClaim::resource_id ||
            e.data.size() < 36 || !(e.op == Op::ReceiveRecoveryClaim ? std::equal(e.data.begin(), e.data.begin() + 4, "CRQ1") :
                e.op == Op::ReceiveRestartClaim ? std::equal(e.data.begin(), e.data.begin() + 4, "CRQ4") :
                std::equal(e.data.begin(), e.data.begin() + 4, "CRQ2") || std::equal(e.data.begin(), e.data.begin() + 4, "CRQ3") ||
                std::equal(e.data.begin(), e.data.begin() + 4, "CRQ5")) || !e.credits)
            return fail(error, "recovery claim has no exact distinct original/new identity or canonical preparation");
        if (e.op == Op::ReceiveResumeClaim) {
            const auto predecessor = all.find(e.predecessor);
            if (!hex(e.predecessor, 32) || predecessor == all.end() || !predecessor->second.ended || !predecessor->second.verified() ||
                predecessor->second.context.store != e.begin.store || predecessor->second.context.subject != e.begin.subject)
                return fail(error, "resume predecessor is not an independently completed original verification");
            const auto& resources = predecessor->second.resources;
            const auto prior = std::find_if(resources.begin(), resources.end(), [](const auto& r) { return r.id == ControlCleanupReceiveRecoveryClaim::resource_id; });
            const bool restart = prior != resources.end() && prior->prepared.size() >= 4 && std::equal(prior->prepared.begin(), prior->prepared.begin() + 4, "CRQ4");
            if (prior == resources.end() || prior->prepared.size() < 4 || (!restart && !std::equal(prior->prepared.begin(), prior->prepared.begin() + 4, "CRQ1")) ||
                prior->retirement_evidence != e.predecessor_terminal || e.predecessor_terminal.size() < 5 ||
                !std::equal(e.predecessor_terminal.begin(), e.predecessor_terminal.begin() + 4, restart ? "CRE4" : "CRE1") || e.predecessor_terminal[4] != 1 ||
                !std::equal(e.data.begin(), e.data.begin() + 4, restart ? "CRQ5" : e.data[3] == '2' ? "CRQ2" : "CRQ3"))
                return fail(error, "resume predecessor has no exact verified-prefix cleanup proof");
        }
        std::vector<ControlCleanupResource*> participants;
        if (e.op == Op::ReceiveRestartClaim) {
            const auto predecessor = all.find(e.predecessor);
            if (!hex(e.predecessor, 32) || predecessor == all.end() || predecessor->second.context.store != e.begin.store ||
                predecessor->second.context.subject != e.begin.subject || predecessor->second.context.runtime_id == e.begin.runtime_id ||
                (predecessor->second.context.process_id == e.begin.process_id && predecessor->second.context.process_created == e.begin.process_created))
                return fail(error, "restart claim has no exact distinct departed receive participant");
            for (uint64_t id : {64, 65, 66}) {
                auto& resources = predecessor->second.resources;
                const auto prior = std::find_if(resources.begin(), resources.end(), [id](const auto& r) { return r.id == id; });
                if (prior == resources.end() || !prior->recovery_session.empty() || prior->disposition == ControlCleanupDisposition::Abandoned ||
                    prior->kind != (id == 66 ? ControlCleanupResourceKind::FileSource : ControlCleanupResourceKind::FileReceive) ||
                    (id == 64 && (prior->prepared != e.predecessor_preparation || prior->prepared.size() < 4 ||
                        (!std::equal(prior->prepared.begin(), prior->prepared.begin() + 4, "CRQ3") &&
                         !std::equal(prior->prepared.begin(), prior->prepared.begin() + 4, "CRQ5")))))
                    return fail(error, "restart participant is missing, abandoned or already claimed");
                participants.push_back(&*prior);
            }
        }
        std::vector<ControlCleanupResource*> originals;
        for (const auto id : {e.resource, e.original_file, e.original_sidecar}) {
            const auto original = std::find_if(s.resources.begin(), s.resources.end(), [id](const auto& r) { return r.id == id; });
            if (original == s.resources.end() || original->disposition != ControlCleanupDisposition::Open || original->effect_pending ||
                original->recovery_session != (e.op == Op::ReceiveRecoveryClaim ? std::string{} : e.predecessor))
                return fail(error, "original recovery transaction is unavailable, unresolved or already claimed");
            originals.push_back(&*original);
        }
        Event begin; begin.op = Op::Begin; begin.begin = e.begin;
        if (!apply(all, expected, limits, begin, error)) return false;
        Event prepare; prepare.op = Op::PrepareCleanup; prepare.session = e.begin.session_id; prepare.resource = e.claim_resource;
        prepare.kind = ControlCleanupResourceKind::FileReceive; prepare.credits = e.credits; prepare.data = e.data;
        if (!apply(all, expected, limits, prepare, error)) return false;
        all.at(e.begin.session_id).recovery_root = e.session;
        for (auto* original : originals) original->recovery_session = e.begin.session_id;
        for (auto* participant : participants) participant->recovery_session = e.begin.session_id;
        return true;
    }
    if (e.op == Op::End) {
        if (std::any_of(s.resources.begin(), s.resources.end(), [](const auto& r) { return !r.recovery_session.empty(); }))
            return fail(error, "a fenced original session requires independent recovery adjudication before End");
        if (s.ended) return fail(error, "cleanup session was already ended");
        s.ended = true; return true;
    }
    if (!e.resource) return fail(error, "cleanup resource id must not be zero");
    auto resource = std::find_if(s.resources.begin(), s.resources.end(), [&](const auto& item) { return item.id == e.resource; });
    if (e.op == Op::Prepare || e.op == Op::PrepareCleanup) {
        size_t count = 0; for (const auto& [id, entry] : all) count += entry.resources.size();
        if (s.ended || resource != s.resources.end() || count >= limits.max_resources ||
            e.kind < ControlCleanupResourceKind::Input || e.kind > ControlCleanupResourceKind::Power ||
            (e.op == Op::PrepareCleanup && (!e.credits || e.credits > limits.max_records)))
            return fail(error, "cleanup resource cannot be prepared after end, reused, or outside its limit");
        ControlCleanupResource r; r.id = e.resource; r.kind = e.kind; r.prepared = e.data;
        r.cleanup_records_remaining = static_cast<size_t>(e.credits);
        s.resources.push_back(std::move(r)); return true;
    }
    if (resource == s.resources.end()) return fail(error, "cleanup resource has no durable preparation");
    auto& r = *resource;
    if (!r.recovery_session.empty()) return fail(error, "original resource is fenced by its durable recovery claimant");
    if (r.disposition == ControlCleanupDisposition::Verified || r.disposition == ControlCleanupDisposition::Abandoned)
        return fail(error, "cleanup resource already has a terminal outcome");
    switch (e.op) {
    case Op::ReserveCleanup:
        if (r.disposition != ControlCleanupDisposition::Open || e.credits <= r.cleanup_records_remaining ||
            e.credits > limits.max_records || !e.data.empty())
            return fail(error, "cleanup reserve must increase before resource retirement");
        r.cleanup_records_remaining = static_cast<size_t>(e.credits); break;
    case Op::Intent: case Op::CleanupIntent:
        if ((s.ended && r.disposition != ControlCleanupDisposition::Retiring) ||
            r.effect_pending || !e.effect || e.effect != r.effect_sequence + 1 || e.data.empty())
            return fail(error, "cleanup effect intent is unresolved, out of order, or empty");
        if (e.op == Op::CleanupIntent) {
            if (r.disposition != ControlCleanupDisposition::Retiring || r.cleanup_records_remaining < 2)
                return fail(error, "cleanup effect requires retirement and two reserved records");
            r.cleanup_records_remaining -= 2;
        }
        r.effect_pending = true; r.effect_not_submitted = false; r.effect_sequence = e.effect;
        r.effect_intent = e.data; r.effect_result.clear(); break;
    case Op::NotSubmitted:
        if (r.disposition != ControlCleanupDisposition::Retiring || !r.cleanup_records_remaining || e.data.empty() ||
            !e.effect || (r.effect_pending ? (e.effect != r.effect_sequence || e.data != r.effect_intent) :
                (r.effect_sequence == UINT64_MAX || e.effect != r.effect_sequence + 1)))
            return fail(error, "not-submitted evidence requires the exact original intent and cleanup capacity");
        --r.cleanup_records_remaining;
        r.effect_sequence = e.effect; r.effect_intent = e.data; r.effect_pending = false;
        r.effect_not_submitted = true; r.effect_result = {'C', 'I', 'V', '1'}; break;
    case Op::Result:
        if (!r.effect_pending || e.effect != r.effect_sequence || e.data.empty())
            return fail(error, "cleanup effect result does not match the unresolved intent");
        r.effect_pending = false; r.effect_result = e.data; break;
    case Op::Retire:
        if (r.disposition != ControlCleanupDisposition::Open) return fail(error, "cleanup resource is already retiring");
        r.disposition = ControlCleanupDisposition::Retiring; break;
    case Op::Verify: case Op::Abandon:
        if (r.disposition != ControlCleanupDisposition::Retiring || e.data.empty())
            return fail(error, "cleanup terminal outcome requires retirement and explicit evidence");
        r.disposition = e.op == Op::Verify ? ControlCleanupDisposition::Verified : ControlCleanupDisposition::Abandoned;
        r.retirement_evidence = e.data;
        r.cleanup_records_remaining = 0;
        // Full owner/backend retirement may resolve an effect whose result
        // was lost. An API's success result alone never reaches this state.
        if (e.op == Op::Verify) r.effect_pending = false;
        break;
    default: return fail(error, "invalid cleanup resource transition");
    }
    return true;
}
std::wstring filename(uint64_t sequence) {
    auto n = std::to_wstring(sequence);
    return std::wstring(kPrefix) + std::wstring(20 - n.size(), L'0') + n + L".ccj";
}
bool parse_name(const std::wstring& name, uint64_t& seq) {
    if (name.size() != 32 || !name.starts_with(kPrefix) || !name.ends_with(L".ccj")) return false;
    seq = 0;
    for (size_t i = 8; i != 28; ++i) {
        if (name[i] < L'0' || name[i] > L'9') return false;
        const uint64_t digit = name[i] - L'0';
        if (seq > (UINT64_MAX - digit) / 10) return false;
        seq = seq * 10 + digit;
    }
    return seq && filename(seq) == name;
}
bool temporary_name(const std::wstring& name) {
    if (!name.starts_with(L".chast-stage-") || name.size() != 45) return false;
    return std::all_of(name.begin() + 13, name.end(), [](wchar_t c) {
        return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'); });
}
bool read_record(HANDLE h, Bytes& data, std::string* error) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 84 || size.QuadPart > kMaxRecord)
        return fail(error, "cleanup final record is empty, truncated, or oversized; preserve evidence");
    data.resize(static_cast<size_t>(size.QuadPart)); DWORD read = 0;
    if (!ReadFile(h, data.data(), static_cast<DWORD>(data.size()), &read, nullptr) || read != data.size())
        return win_fail(error, "cannot read the complete cleanup record");
    return true;
}
Bytes frame(uint64_t sequence, const Digest& previous, const Event& event, Digest& hash) {
    Bytes b{'C', 'C', 'J', '1'}; number(b, sequence, 8);
    b.insert(b.end(), previous.begin(), previous.end()); blob(b, encode(event));
    if (!sha256(b.data(), b.size(), hash)) return {};
    b.insert(b.end(), hash.begin(), hash.end()); return b;
}
bool unframe(const Bytes& b, uint64_t seq, const Digest& previous, Event& event, Digest& hash) {
    Reader r{b}; auto magic = r.bytes(4);
    if (magic != Bytes({'C', 'C', 'J', '1'}) || r.number(8) != seq) return false;
    auto prior = r.bytes(32); if (!r.good || !std::equal(prior.begin(), prior.end(), previous.begin())) return false;
    auto payload = r.blob(kMaxRecord); const size_t hashed = r.at; auto checksum = r.bytes(32);
    if (!r.good || r.at != b.size() || !sha256(b.data(), hashed, hash) ||
        !std::equal(checksum.begin(), checksum.end(), hash.begin())) return false;
    return decode(payload, event);
}
ControlCleanupRecord history_record(uint64_t sequence, const Digest& previous, const Digest& digest, const Event& event) {
    ControlCleanupRecord record;
    record.sequence = sequence; record.resource = event.resource; record.effect_sequence = event.effect;
    record.cleanup_records = event.credits; record.kind = event.op; record.resource_kind = event.kind;
    record.data = event.data; record.previous = previous; record.digest = digest;
    if (claim_op(event.op)) record.claim = ControlCleanupClaimRecord{event.begin, event.session, event.predecessor,
        event.original_file, event.original_sidecar, event.claim_resource, event.expected_sequence,
        event.expected_head, event.predecessor_terminal, event.predecessor_preparation, event.source_sessions};
    return record;
}
struct HistorySelection {
    std::string session;
    uint64_t resource = 0;
    size_t budget = 0, bytes = 0;
    bool exceeded = false;
    std::vector<ControlCleanupRecord> records;
    void append(uint64_t sequence, const Digest& previous, const Digest& digest, const Event& event) {
        // The claim is a separate resource owner; original native histories
        // retain their exact operations. Replay still validates its full frame.
        if (claim_op(event.op) ? event.begin.session_id != session || event.claim_resource != resource :
            event.op == Op::Begin ? event.begin.session_id != session :
            (event.session != session || (event.op != Op::End && event.resource != resource))) return;
        if (exceeded || event.data.size() > budget - bytes) { exceeded = true; return; }
        bytes += event.data.size();
        records.push_back(history_record(sequence, previous, digest, event));
    }
};
struct JournalHistorySelection {
    size_t budget = 0, bytes = 0;
    bool exceeded = false;
    std::vector<ControlCleanupJournalRecord> records;
    void append(uint64_t sequence, const Digest& previous, const Digest& digest, const Event& event, const Bytes& frame) {
        if (exceeded || frame.size() > budget - bytes) { exceeded = true; return; }
        bytes += frame.size();
        ControlCleanupJournalRecord record;
        record.session = event.op == Op::Begin || claim_op(event.op) ? event.begin.session_id : event.session;
        record.operation = history_record(sequence, previous, digest, event); record.frame = frame;
        records.push_back(std::move(record));
    }
};
bool replay(const std::filesystem::path& root, const ControlCleanupStoreIdentity& expected,
    const ControlCleanupJournalOptions& options, Sessions& state, uint64_t& sequence, Digest& head,
    std::string* error, HistorySelection* history = nullptr, JournalHistorySelection* whole = nullptr) {
    if (!machine_state_directory_trusted(root.wstring(), error)) return false;
    std::map<uint64_t, std::filesystem::path> records;
    WIN32_FIND_DATAW entry{};
    const auto pattern = (root / L"*").wstring();
    HANDLE search = FindFirstFileW(pattern.c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) return win_fail(error, "cannot enumerate the cleanup journal");
    bool scan_ok = true;
    do {
        const std::wstring name(entry.cFileName);
        if (name == L"." || name == L".." || name == kLock) continue;
        if ((entry.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
            scan_ok = fail(error, "unexpected directory or reparse point in cleanup store; preserve evidence"); break;
        }
        if (temporary_name(name)) continue;
        uint64_t seq = 0;
        if (!parse_name(name, seq) || seq > options.max_records || !records.emplace(seq, root / name).second) {
            scan_ok = fail(error, "unknown or excessive cleanup final record; preserve evidence"); break;
        }
    } while (FindNextFileW(search, &entry));
    const DWORD scan_error = GetLastError(); FindClose(search);
    if (!scan_ok) return false;
    if (scan_error != ERROR_NO_MORE_FILES) return fail(error, "cleanup journal enumeration did not finish");
    for (const auto& [seq, file_path] : records) {
        if (seq != sequence + 1) return fail(error, "cleanup journal chain has a missing record; preserve evidence");
        Handle file(CreateFileW(file_path.c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        Bytes bytes; Event event; Digest hash{};
        if (!file.valid()) return win_fail(error, "cannot open a cleanup final record without following links");
        if (!machine_state_store_identity_matches(file.value, file_path.wstring(), error) || !read_record(file.value, bytes, error)) return false;
        if (!unframe(bytes, seq, head, event, hash))
            return fail(error, "cleanup frame checksum, sequence, or canonical encoding is invalid; preserve evidence");
        if (claim_op(event.op) && (event.expected_sequence != sequence || event.expected_head != head))
            return fail(error, "recovery claim was not made at its recorded original chain point");
        if (!apply(state, expected, options, event, error)) return false;
        if (settlement_records(state) > options.max_records - static_cast<size_t>(seq))
            return fail(error, "cleanup history violates its reserved settlement capacity");
        if (history) history->append(seq, head, hash, event);
        if (whole) whole->append(seq, head, hash, event, bytes);
        sequence = seq; head = hash;
    }
    return true;
}
} // namespace

bool ControlCleanupSession::verified() const {
    return adjudication_session.empty() && ended && std::all_of(resources.begin(), resources.end(), [](const auto& r) {
        return r.disposition == ControlCleanupDisposition::Verified; });
}
bool ControlCleanupSession::outstanding() const {
    return !adjudication_session.empty() || !ended || std::any_of(resources.begin(), resources.end(), [](const auto& r) {
        return r.disposition == ControlCleanupDisposition::Open || r.disposition == ControlCleanupDisposition::Retiring; });
}

struct ControlCleanupJournal::Impl {
    std::filesystem::path root;
    ControlCleanupStoreIdentity identity;
    ControlCleanupJournalOptions options;
    std::shared_ptr<const void> history_owner = std::make_shared<const int>(0);
    std::vector<Handle> anchors;
    Handle writer;
    OVERLAPPED lock{};
    mutable std::mutex mutex;
    Sessions state;
    uint64_t sequence = 0;
    Digest head{};
    bool poisoned = false;
    struct Request {
        std::function<bool(std::string*)> call;
        ControlCleanupStorePoint point;
        std::string error;
        std::mutex mutex;
        std::condition_variable wake;
        bool done = false, result = false;
    };
    std::mutex requests_mutex;
    std::condition_variable wake;
    std::deque<std::shared_ptr<Request>> requests;
    std::thread thread;
    std::atomic<DWORD> thread_id{0};
    uint64_t thread_created = 0;
    ControlCleanupContext process;
    bool stopping = false;
    static constexpr size_t kMaxQueuedRequests = 128;

    ~Impl() {
        { std::lock_guard guard(requests_mutex); stopping = true; }
        wake.notify_all();
        if (thread.joinable()) thread.join();
    }
    void poison() { std::lock_guard guard(mutex); poisoned = true; }
    bool original_process(std::string* error, bool first = false) {
        HANDLE token = nullptr;
        if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
            Handle unexpected(token); return fail(error, "cleanup writer cannot use a thread impersonation token");
        }
        if (GetLastError() != ERROR_NO_TOKEN) return win_fail(error, "cannot verify original cleanup writer identity");
        ControlCleanupContext actual; FILETIME created{}, exited{}, kernel{}, user{};
        if (!capture_control_cleanup_process(actual, error) || !GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
            return fail(error, "cannot query original cleanup writer process/thread");
        const uint64_t creation = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
        if (actual.store.owner_sid != identity.owner_sid || !creation || GetCurrentThreadId() != thread_id.load())
            return fail(error, "cleanup writer belongs to a different original process owner/thread");
        if (first) { process = std::move(actual); thread_created = creation; }
        else if (actual.process_id != process.process_id || actual.process_created != process.process_created ||
            actual.os_session_id != process.os_session_id || creation != thread_created)
            return fail(error, "cleanup writer original process/thread creation identity changed");
        return true;
    }
    bool start(std::string* error) {
        try { thread = std::thread([this] {
            thread_id = GetCurrentThreadId();
            std::string startup_error; bool ready = false;
            try { ready = original_process(&startup_error, true); } catch (...) {}
            for (;;) {
                std::shared_ptr<Request> request;
                { std::unique_lock guard(requests_mutex);
                  wake.wait(guard, [this] { return stopping || !requests.empty(); });
                  if (requests.empty()) break;
                  request = std::move(requests.front()); requests.pop_front(); }
                bool result = false;
                try {
                    if (!ready) {
                        poison();
                        fail(&request->error, startup_error.empty() ? "original cleanup writer identity is unavailable" : startup_error);
                    } else if (original_process(&request->error)) {
                        if (options.store_observer) options.store_observer(request->point);
                        // A trace callback cannot authorize a changed identity.
                        if (original_process(&request->error)) result = request->call(&request->error);
                        else poison();
                    } else poison();
                } catch (...) {
                    poison();
                    try { request->error = "cleanup writer failed unexpectedly; preserve original evidence"; } catch (...) {}
                }
                { std::lock_guard guard(request->mutex); request->result = result; request->done = true; }
                request->wake.notify_one();
            }
            // Drain accepted work, then close the exclusive lock and its pinned
            // anchors on this same original thread before destruction joins it.
            try { if (options.store_observer) options.store_observer(ControlCleanupStorePoint::Close); } catch (...) {}
            writer = Handle(); anchors.clear();
        }); } catch (...) { return fail(error, "cannot start the original cleanup process writer"); }
        return true;
    }
    bool invoke(ControlCleanupStorePoint point, std::function<bool(std::string*)> call, std::string* error) {
        if (error) error->clear();
        if (GetCurrentThreadId() == thread_id.load()) return fail(error, "cleanup writer cannot synchronously reenter its own mutation queue");
        std::shared_ptr<Request> request;
        try { request = std::make_shared<Request>(); request->point = point; request->call = std::move(call);
            std::lock_guard guard(requests_mutex);
            if (stopping || !thread.joinable() || requests.size() >= kMaxQueuedRequests)
                return fail(error, "original cleanup writer is stopped or its request queue is full");
            requests.push_back(request);
        } catch (...) { return fail(error, "cannot retain an original cleanup writer request"); }
        wake.notify_one();
        std::unique_lock guard(request->mutex); request->wake.wait(guard, [&] { return request->done; });
        if (error) *error = request->error;
        return request->result;
    }
    bool initialize(std::string* error);
    bool replay_original(std::string* error) {
        Sessions next; uint64_t count = 0; Digest digest{};
        if (!replay(root, identity, options, next, count, digest, error)) { poison(); return false; }
        std::lock_guard guard(mutex); state.swap(next); sequence = count; head = digest; poisoned = false; return true;
    }
    bool history_original(const std::string& session, uint64_t resource, size_t budget,
        ControlCleanupSession& out, std::vector<ControlCleanupRecord>& records, uint64_t& count, Digest& digest, std::string* error) {
        uint64_t acknowledged = 0; Digest acknowledged_head{};
        { std::lock_guard guard(mutex);
          if (poisoned) return fail(error, "cleanup history needs original reconciliation before reading");
          const auto found = state.find(session);
          if (found == state.end() || std::none_of(found->second.resources.begin(), found->second.resources.end(),
              [resource](const auto& value) { return value.id == resource; }))
              return fail(error, "cleanup history has no exact original session/resource");
          acknowledged = sequence; acknowledged_head = head; }
        Sessions verified; HistorySelection selected{session, resource, budget};
        if (!replay(root, identity, options, verified, count, digest, error, &selected)) { poison(); return false; }
        if (count != acknowledged || digest != acknowledged_head) {
            poison(); return fail(error, "cleanup history differs from acknowledged chain; preserve evidence and reconcile");
        }
        if (selected.exceeded) return fail(error, "complete cleanup resource history exceeds the requested byte budget");
        const auto found = verified.find(session);
        if (found == verified.end()) { poison(); return fail(error, "original cleanup history session disappeared"); }
        out.context = found->second.context; out.ended = found->second.ended;
        for (const auto& value : found->second.resources) if (value.id == resource) out.resources.push_back(value);
        if (out.resources.size() != 1 || selected.records.empty()) {
            poison(); return fail(error, "original cleanup resource history disappeared");
        }
        records.swap(selected.records); return true;
    }

    bool store_history_original(size_t budget, std::vector<ControlCleanupSession>& out,
        std::vector<ControlCleanupJournalRecord>& records, uint64_t& count, Digest& digest,
        size_t& frame_bytes, std::string* error) {
        uint64_t acknowledged = 0; Digest acknowledged_head{};
        { std::lock_guard guard(mutex);
          if (poisoned) return fail(error, "whole cleanup history needs original reconciliation before reading");
          acknowledged = sequence; acknowledged_head = head; }
        Sessions verified; JournalHistorySelection selected{budget};
        if (!replay(root, identity, options, verified, count, digest, error, nullptr, &selected)) { poison(); return false; }
        if (count != acknowledged || digest != acknowledged_head) {
            poison(); return fail(error, "whole cleanup history differs from the acknowledged original chain; preserve evidence");
        }
        if (selected.exceeded) return fail(error, "whole cleanup history exceeds its complete frame byte budget");
        for (auto& [id, session] : verified) out.push_back(std::move(session));
        frame_bytes = selected.bytes; records.swap(selected.records); return true;
    }
    bool checkpoint(ControlCleanupWritePoint point, std::string* error) {
        if (!options.write_checkpoint) return true;
        bool accepted = false;
        try { accepted = options.write_checkpoint(point); } catch (...) {}
        if (!original_process(error)) { poison(); return false; }
        if (accepted) return true;
        return fail(error, "cleanup journal write checkpoint failed");
    }
    bool commit(Event event, std::string* error) {
        return invoke(ControlCleanupStorePoint::Commit, [this, event = std::move(event)](auto* error) { return commit_original(event, error); }, error);
    }
    bool commit_original(const Event& event, std::string* error) {
        if (error) error->clear();
        Sessions next; uint64_t previous_sequence = 0; Digest previous_head{};
        { std::lock_guard guard(mutex);
          if (poisoned) return fail(error, "cleanup journal needs reopen after uncertain publication");
          next = state; previous_sequence = sequence; previous_head = head; }
        if (previous_sequence >= options.max_records) return fail(error, "cleanup journal is full; preserve history and refuse new effects");
        if (claim_op(event.op) && (event.expected_sequence != previous_sequence || event.expected_head != previous_head))
            return fail(error, "recovery claim original history changed before atomic publication");
        if (!apply(next, identity, options, event, error)) return false;
        // New effects must not consume the slots needed to record their
        // result and settle every current resource/session. Terminal proof
        // can resolve a missing result, so its reservation is released too.
        const auto reserved = settlement_records(next);
        if (reserved > options.max_records - static_cast<size_t>(previous_sequence + 1))
            return fail(error, "cleanup journal reserves remaining records for existing obligations");
        Digest hash{}; auto bytes = frame(previous_sequence + 1, previous_head, event, hash);
        if (bytes.empty() || bytes.size() > kMaxRecord) return fail(error, "cannot encode the bounded cleanup frame");
        const auto destination = (root / filename(previous_sequence + 1)).wstring();
        std::wstring staged;
        Handle file(create_staged_machine_state_file(destination, staged, error));
        if (!file.valid()) return false;
        bool published = false;
        auto discard = [&] { if (!published) discard_staged_machine_state_file(file.value, staged); };
        if (!checkpoint(ControlCleanupWritePoint::Staged, error)) { discard(); return false; }
        DWORD written = 0;
        if (!WriteFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) || written != bytes.size()) {
            win_fail(error, "cannot write the complete cleanup frame"); discard(); return false;
        }
        if (!checkpoint(ControlCleanupWritePoint::Written, error)) { discard(); return false; }
        if (!FlushFileBuffers(file.value)) { win_fail(error, "cannot flush the cleanup frame"); discard(); return false; }
        if (!checkpoint(ControlCleanupWritePoint::Flushed, error)) { discard(); return false; }
        if (!publish_staged_machine_state_file(file.value, staged, destination, error)) {
            // Publication might have succeeded before final verification.
            // No memory-only retry may reuse this sequence or assume idle.
            poison(); discard(); return false;
        }
        published = true;
        if (!checkpoint(ControlCleanupWritePoint::Published, error)) { poison(); return false; }
        { std::lock_guard guard(mutex); state.swap(next); sequence = previous_sequence + 1; head = hash; }
        return true;
    }
};

bool ControlCleanupJournal::Impl::initialize(std::string* error) {
    if (!machine_state_directory_trusted(root.wstring(), error)) return false;
    // Hold every ancestor without delete sharing. Final files are opened
    // no-follow; a reparse ancestor must also be refused before using a path.
    std::vector<std::filesystem::path> paths;
    for (auto p = root; !p.empty(); p = p.parent_path()) {
        paths.push_back(p); if (p == p.parent_path()) break;
    }
    for (auto i = paths.rbegin(); i != paths.rend(); ++i) {
        Handle h(CreateFileW(i->c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        FILE_ATTRIBUTE_TAG_INFO tag{};
        if (!h.valid() || !GetFileInformationByHandleEx(h.value, FileAttributeTagInfo, &tag, sizeof(tag)) ||
            (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !(tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            return fail(error, "cleanup store ancestor is unavailable, replaced, or a reparse point");
        }
        anchors.push_back(std::move(h));
    }
    if (!machine_state_directory_trusted(root.wstring(), error)) return false;
    const auto lock_path = (root / kLock).wstring();
    const auto open_lock = [&] {
        return Handle(CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE | READ_CONTROL,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr));
    };
    writer = open_lock();
    if (!writer.valid() && GetLastError() == ERROR_FILE_NOT_FOUND) {
        // The lock is not a transaction, but a crash between CREATE_NEW and
        // ACL hardening must not leave an unusable final-name lock either.
        // Publish even this empty file from a fully trusted flushed stage.
        std::wstring staged;
        Handle file(create_staged_machine_state_file(lock_path, staged, error));
        if (!file.valid()) return false;
        if (!checkpoint(ControlCleanupWritePoint::LockStaged, error)) {
            discard_staged_machine_state_file(file.value, staged); return false;
        }
        const bool published = publish_staged_machine_state_file(file.value, staged, lock_path, error);
        if (!published) discard_staged_machine_state_file(file.value, staged);
        // A competing opener may have won no-replace publication. Close our
        // staging handle before reopening the one final protected lock.
        file = Handle();
        if (published && !checkpoint(ControlCleanupWritePoint::LockPublished, error)) return false;
        writer = open_lock();
        if (writer.valid() && error) error->clear();
    }
    if (!writer.valid()) return win_fail(error, "cannot open cleanup writer lock");
    if (!machine_state_store_identity_matches(writer.value, lock_path, error)) return false;
    if (!LockFileEx(writer.value, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &lock)) {
        return win_fail(error, "another cleanup journal writer holds the byte lock");
    }
    return replay_original(error);
}

ControlCleanupJournal::ControlCleanupJournal(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ControlCleanupResourceHistory::ControlCleanupResourceHistory(std::shared_ptr<const void> owner, ControlCleanupSession session,
    uint64_t resource, uint64_t sequence, Digest head, std::vector<ControlCleanupRecord> records)
    : owner_(std::move(owner)), session_(std::move(session)), resource_(resource), sequence_(sequence), head_(head), records_(std::move(records)) {}
std::shared_ptr<const ControlCleanupResourceHistory> ControlCleanupJournalHistory::resource_history(
    const std::string& session, uint64_t resource, std::string* error) const {
    if (error) error->clear();
    const auto found = std::find_if(sessions_.begin(), sessions_.end(), [&](const auto& s) { return s.context.session_id == session; });
    if (found == sessions_.end() || !resource) { fail(error, "complete source has no exact session/resource"); return {}; }
    const auto r = std::find_if(found->resources.begin(), found->resources.end(), [&](const auto& value) { return value.id == resource; });
    if (r == found->resources.end()) { fail(error, "complete source has no exact prepared resource"); return {}; }
    auto owner = *found; owner.resources = {*r}; std::vector<ControlCleanupRecord> records;
    for (const auto& entry : records_) {
        if (entry.session != session) continue;
        const auto& op = entry.operation;
        if (op.claim ? op.claim->claim_resource == resource : op.kind == Op::Begin || op.kind == Op::End || op.resource == resource) records.push_back(op);
    }
    return std::shared_ptr<const ControlCleanupResourceHistory>(new const ControlCleanupResourceHistory(
        owner_, std::move(owner), resource, sequence_, head_, std::move(records)));
}
ControlCleanupJournal::~ControlCleanupJournal() = default;
std::unique_ptr<ControlCleanupJournal> ControlCleanupJournal::open(const std::wstring& path,
    const ControlCleanupStoreIdentity& expected, std::string* error, ControlCleanupJournalOptions options) {
    if (error) error->clear();
    if (!valid_store(expected) || !options.max_records || options.max_records > 65536 ||
        !options.max_sessions || options.max_sessions > 1024 || !options.max_resources || options.max_resources > 4096) {
        fail(error, "invalid cleanup store identity or bounds"); return {};
    }
    auto impl = std::make_unique<Impl>(); impl->identity = expected; impl->options = std::move(options);
    std::error_code ec; impl->root = std::filesystem::absolute(path, ec).lexically_normal();
    if (ec || path.empty() || !impl->root.is_absolute()) {
        fail(error, "cannot resolve the explicit cleanup store root"); return {};
    }
    auto* original = impl.get();
    if (!impl->start(error) || !impl->invoke(ControlCleanupStorePoint::Open,
        [original](auto* error) { return original->initialize(error); }, error)) return {};
    return std::unique_ptr<ControlCleanupJournal>(new ControlCleanupJournal(std::move(impl)));
}

bool ControlCleanupJournal::begin(const ControlCleanupContext& c, std::string* error) {
    Event e; e.op = Op::Begin; e.begin = c; return impl_->commit(std::move(e), error);
}
bool ControlCleanupJournal::prepare(const std::string& s, uint64_t r, ControlCleanupResourceKind k, const Bytes& d, std::string* error) {
    Event e; e.op = Op::Prepare; e.session = s; e.resource = r; e.kind = k; e.data = d; return impl_->commit(std::move(e), error);
}
bool ControlCleanupJournal::effect_intent(const std::string& s, uint64_t r, uint64_t n, const Bytes& d, std::string* error) {
    Event e; e.op = Op::Intent; e.session = s; e.resource = r; e.effect = n; e.data = d; return impl_->commit(std::move(e), error);
}
bool ControlCleanupJournal::prepare_with_cleanup(const std::string& s, uint64_t r, ControlCleanupResourceKind k,
    const Bytes& d, size_t credits, std::string* error) {
    Event e; e.op = Op::PrepareCleanup; e.session = s; e.resource = r; e.kind = k; e.data = d; e.credits = credits;
    return impl_->commit(std::move(e), error);
}
bool ControlCleanupJournal::reserve_cleanup(const std::string& s, uint64_t r, size_t credits, std::string* error) {
    Event e; e.op = Op::ReserveCleanup; e.session = s; e.resource = r; e.credits = credits;
    return impl_->commit(std::move(e), error);
}
bool ControlCleanupJournal::cleanup_intent(const std::string& s, uint64_t r, uint64_t n, const Bytes& d, std::string* error) {
    Event e; e.op = Op::CleanupIntent; e.session = s; e.resource = r; e.effect = n; e.data = d;
    return impl_->commit(std::move(e), error);
}
bool ControlCleanupJournal::effect_not_submitted(const std::string& s, uint64_t r, uint64_t n, const Bytes& d, std::string* error) {
    Event e; e.op = Op::NotSubmitted; e.session = s; e.resource = r; e.effect = n; e.data = d;
    return impl_->commit(std::move(e), error);
}
bool ControlCleanupJournal::effect_result(const std::string& s, uint64_t r, uint64_t n, const Bytes& d, std::string* error) {
    Event e; e.op = Op::Result; e.session = s; e.resource = r; e.effect = n; e.data = d; return impl_->commit(std::move(e), error);
}
bool ControlCleanupJournal::retire(const std::string& s, uint64_t r, std::string* error) {
    Event e; e.op = Op::Retire; e.session = s; e.resource = r; return impl_->commit(std::move(e), error);
}
bool ControlCleanupJournal::verify(const std::string& s, uint64_t r, const Bytes& d, std::string* error) {
    Event e; e.op = Op::Verify; e.session = s; e.resource = r; e.data = d; return impl_->commit(std::move(e), error);
}
bool ControlCleanupJournal::abandon(const std::string& s, uint64_t r, const Bytes& d, std::string* error) {
    Event e; e.op = Op::Abandon; e.session = s; e.resource = r; e.data = d; return impl_->commit(std::move(e), error);
}
bool ControlCleanupJournal::end(const std::string& s, std::string* error) {
    Event e; e.op = Op::End; e.session = s; return impl_->commit(std::move(e), error);
}
std::vector<ControlCleanupSession> ControlCleanupJournal::sessions() const {
    std::lock_guard lock(impl_->mutex); std::vector<ControlCleanupSession> result;
    for (const auto& [id, s] : impl_->state) result.push_back(s); return result;
}
uint64_t ControlCleanupJournal::sequence() const { std::lock_guard lock(impl_->mutex); return impl_->sequence; }
Digest ControlCleanupJournal::head() const { std::lock_guard lock(impl_->mutex); return impl_->head; }
bool ControlCleanupJournal::requires_reopen() const { std::lock_guard lock(impl_->mutex); return impl_->poisoned; }
std::shared_ptr<const ControlCleanupResourceHistory> ControlCleanupJournal::resource_history(
    const std::string& session, uint64_t resource, std::string* error, size_t budget) {
    if (error) error->clear();
    if (!hex(session, 32) || !resource || !budget || budget > uint64_t{65536} * kMaxPayload) {
        fail(error, "invalid original cleanup history identity or byte budget"); return {};
    }
    ControlCleanupSession original; std::vector<ControlCleanupRecord> records; uint64_t count = 0; Digest digest{};
    if (!impl_->invoke(ControlCleanupStorePoint::History,
        [this, &original, &records, &count, &digest, session, resource, budget](auto* error) {
            return impl_->history_original(session, resource, budget, original, records, count, digest, error);
        }, error)) return {};
    return std::shared_ptr<const ControlCleanupResourceHistory>(new const ControlCleanupResourceHistory(
        impl_->history_owner, std::move(original), resource, count, digest, std::move(records)));
}
bool ControlCleanupJournal::history_current(const ControlCleanupResourceHistory& history) const {
    std::lock_guard guard(impl_->mutex);
    return !impl_->poisoned && history.owner_ == impl_->history_owner && history.sequence_ == impl_->sequence && history.head_ == impl_->head;
}
ControlCleanupJournalHistory::ControlCleanupJournalHistory(std::shared_ptr<const void> owner, ControlCleanupStoreIdentity store,
    std::vector<ControlCleanupSession> sessions, std::vector<ControlCleanupJournalRecord> records,
    uint64_t sequence, Digest head, size_t bytes)
    : owner_(std::move(owner)), store_(std::move(store)), sessions_(std::move(sessions)), records_(std::move(records)),
      sequence_(sequence), frame_bytes_(bytes), head_(head) {}
std::shared_ptr<const ControlCleanupJournalHistory> ControlCleanupJournal::store_history(std::string* error, size_t budget) {
    if (error) error->clear();
    if (!budget || budget > uint64_t{65536} * kMaxRecord) { fail(error, "invalid whole cleanup frame byte budget"); return {}; }
    std::vector<ControlCleanupSession> sessions; std::vector<ControlCleanupJournalRecord> records;
    uint64_t count = 0; Digest digest{}; size_t bytes = 0;
    if (!impl_->invoke(ControlCleanupStorePoint::History,
        [this, budget, &sessions, &records, &count, &digest, &bytes](auto* error) {
            return impl_->store_history_original(budget, sessions, records, count, digest, bytes, error);
        }, error)) return {};
    return std::shared_ptr<const ControlCleanupJournalHistory>(new ControlCleanupJournalHistory(
        impl_->history_owner, impl_->identity, std::move(sessions), std::move(records), count, digest, bytes));
}
bool ControlCleanupJournal::history_current(const ControlCleanupJournalHistory& history) const {
    std::lock_guard guard(impl_->mutex);
    return !impl_->poisoned && history.owner_ == impl_->history_owner && history.store_ == impl_->identity &&
        history.sequence_ == impl_->sequence && history.head_ == impl_->head;
}
bool ControlCleanupJournal::history_preserved(const ControlCleanupResourceHistory& history, const std::string& claimant) const {
    return history_fenced(history, {}, claimant);
}
bool ControlCleanupJournal::history_fenced(const ControlCleanupResourceHistory& history, const std::string& before, const std::string& claimant) const {
    std::lock_guard guard(impl_->mutex);
    if (impl_->poisoned || history.owner_ != impl_->history_owner) return false;
    const auto session = impl_->state.find(history.context().session_id);
    if (session == impl_->state.end() || !session->second.adjudication_session.empty() || session->second.context != history.context() || session->second.ended != history.session_ended()) return false;
    const auto found = std::find_if(session->second.resources.begin(), session->second.resources.end(), [&](const auto& r) { return r.id == history.resource_id(); });
    if (found == session->second.resources.end()) return false;
    const auto& a = *found; const auto& b = history.resource();
    return b.recovery_session == before && a.recovery_session == claimant && a.id == b.id && a.kind == b.kind && a.disposition == b.disposition &&
        a.effect_pending == b.effect_pending && a.effect_not_submitted == b.effect_not_submitted && a.effect_sequence == b.effect_sequence &&
        a.cleanup_records_remaining == b.cleanup_records_remaining && a.prepared == b.prepared && a.effect_intent == b.effect_intent &&
        a.effect_result == b.effect_result && a.retirement_evidence == b.retirement_evidence;
}
std::shared_ptr<ControlCleanupReceiveRecoveryClaim> ControlCleanupJournal::claim_receive_recovery(HostSecurity& security,
    const std::shared_ptr<const ControlCleanupReceiveRecoveryGrant>& grant, int64_t now, std::string* error) {
    if (error) error->clear();
    if (!grant || grant->request_.journal.get() != this || !security.receive_recovery_current(*grant, now, error)) {
        if (error && error->empty()) *error = "recovery grant has no exact original journal/security authority";
        return {};
    }
    auto claim = std::shared_ptr<ControlCleanupReceiveRecoveryClaim>(new ControlCleanupReceiveRecoveryClaim);
    claim->journal_ = grant->request_.journal; claim->grant_ = grant; claim->journal_owner_ = impl_->history_owner;
    claim->proof_ = {'C','R','Q',static_cast<uint8_t>(grant->restarted() ? '4' : '1')}; blob(claim->proof_, grant->evidence()); blob(claim->proof_, grant->history().evidence());
    blob(claim->proof_, grant->ticket_); blob(claim->proof_, grant->producer_exit().evidence());
    if (grant->restarted()) {
        blob(claim->proof_, grant->request_.original_exited->evidence()); blob(claim->proof_, grant->request_.resumed->evidence());
        auto binding = grant->history().checkpoint().binding; binding.offer = grant->offer(); Bytes encoded;
        if (!encode_file_receive_binding(binding, encoded, error)) return {};
        blob(claim->proof_, encoded);
    }
    Event e; e.op = grant->restarted() ? Op::ReceiveRestartClaim : Op::ReceiveRecoveryClaim; e.begin = grant->owner(); e.session = grant->history().context().session_id;
    e.resource = grant->history().checkpoint().binding.resource; e.original_file = grant->history().checkpoint().binding.file_resource;
    e.original_sidecar = grant->history().sidecar_resource(); e.claim_resource = ControlCleanupReceiveRecoveryClaim::resource_id;
    e.expected_sequence = grant->history().chain_sequence(); e.expected_head = grant->history().chain_head(); e.credits = 512; e.data = claim->proof_;
    if (grant->restarted()) { e.predecessor = grant->request_.resumed->context().session_id; e.predecessor_preparation = grant->request_.resumed->claim_preparation(); }
    // Both authorization and the chain CAS run on the original writer queue.
    // No other queued mutation can enter between them and this publication.
    if (!impl_->invoke(ControlCleanupStorePoint::Commit, [this, &security, grant, now, e = std::move(e)](auto* error) {
        return security.receive_recovery_current(*grant, now, error) && impl_->commit_original(e, error);
    }, error)) return {};
    return claim;
}
bool ControlCleanupJournal::receive_claim_current(const ControlCleanupReceiveRecoveryClaim& claim) const {
    std::lock_guard guard(impl_->mutex);
    if (impl_->poisoned || claim.journal_.get() != this || claim.journal_owner_ != impl_->history_owner) return false;
    const auto found = impl_->state.find(claim.owner().session_id);
    if (found == impl_->state.end() || !found->second.adjudication_session.empty() || found->second.context != claim.owner() || found->second.ended) return false;
    const auto resource = std::find_if(found->second.resources.begin(), found->second.resources.end(), [](const auto& r) { return r.id == ControlCleanupReceiveRecoveryClaim::resource_id; });
    return resource != found->second.resources.end() && resource->prepared == claim.proof_ && resource->disposition == ControlCleanupDisposition::Open;
}
std::shared_ptr<ControlCleanupReceiveResumeClaim> ControlCleanupJournal::claim_receive_resume(HostSecurity& security,
    const std::shared_ptr<const ControlCleanupReceiveResumeGrant>& grant, int64_t now, std::string* error) {
    if (error) error->clear();
    if (!grant || grant->authority_->request_.journal.get() != this || !security.receive_resume_current(*grant, now, error)) {
        if (error && error->empty()) *error = "resume grant has no exact current journal/security authority"; return {};
    }
    auto claim = std::shared_ptr<ControlCleanupReceiveResumeClaim>(new ControlCleanupReceiveResumeClaim);
    claim->journal_ = grant->authority_->request_.journal; claim->grant_ = grant; claim->journal_owner_ = impl_->history_owner;
    claim->proof_ = {'C','R','Q',static_cast<uint8_t>(grant->restarted() ? '5' : '3')}; blob(claim->proof_, grant->evidence()); blob(claim->proof_, grant->authority_->ticket_);
    blob(claim->proof_, grant->verification_->evidence()); blob(claim->proof_, grant->verification_->terminal_evidence());
    // CRQ2 persisted only the authority/binding digests, which cannot recover
    // a new generation after producer exit. Keep its historical fence, and
    // persist the exact inputs for new claims without changing their authority.
    blob(claim->proof_, grant->authority_->evidence());
    auto binding = grant->history().checkpoint().binding; binding.offer = grant->offer(); Bytes encoded;
    if (!encode_file_receive_binding(binding, encoded, error)) return {};
    blob(claim->proof_, encoded);
    if (grant->restarted()) blob(claim->proof_, grant->authority_->request_.resumed->evidence());
    Event e; e.op = Op::ReceiveResumeClaim; e.begin = grant->owner(); e.session = grant->history().context().session_id;
    e.resource = grant->history().checkpoint().binding.resource; e.original_file = grant->history().checkpoint().binding.file_resource;
    e.original_sidecar = grant->history().sidecar_resource(); e.claim_resource = claim->resource_id;
    e.expected_sequence = grant->sequence_; e.expected_head = grant->head_; e.credits = 512; e.data = claim->proof_;
    e.predecessor = grant->verification_->recovery_session(); e.predecessor_terminal = grant->verification_->terminal_evidence();
    if (!impl_->invoke(ControlCleanupStorePoint::Commit, [this, &security, grant, now, e = std::move(e)](auto* error) {
        return security.receive_resume_current(*grant, now, error) && impl_->commit_original(e, error);
    }, error)) return {};
    return claim;
}
bool ControlCleanupJournal::receive_resume_claim_current(const ControlCleanupReceiveResumeClaim& claim) const {
    std::lock_guard guard(impl_->mutex);
    if (impl_->poisoned || claim.journal_.get() != this || claim.journal_owner_ != impl_->history_owner) return false;
    const auto found = impl_->state.find(claim.owner().session_id);
    if (found == impl_->state.end() || !found->second.adjudication_session.empty() || found->second.context != claim.owner() || found->second.ended) return false;
    const auto resource = std::find_if(found->second.resources.begin(), found->second.resources.end(), [](const auto& r) { return r.id == ControlCleanupReceiveResumeClaim::resource_id; });
    return resource != found->second.resources.end() && resource->prepared == claim.proof_ && resource->disposition == ControlCleanupDisposition::Open;
}
std::shared_ptr<ControlCleanupAdjudicationClaim> ControlCleanupJournal::claim_adjudication(HostSecurity& security,
    const std::shared_ptr<const ControlCleanupAdjudicationGrant>& grant, int64_t now, std::string* error) {
    if (error) error->clear();
    if (!grant || grant->request_.journal.get() != this || !security.cleanup_adjudication_current(*grant, now, error)) {
        if (error && error->empty()) *error = "adjudication grant has no exact source journal/security authority";
        return {};
    }
    auto claim = std::shared_ptr<ControlCleanupAdjudicationClaim>(new ControlCleanupAdjudicationClaim);
    claim->journal_ = grant->request_.journal; claim->grant_ = grant; claim->journal_owner_ = impl_->history_owner;
    claim->proof_ = {'C','J','A','1'}; blob(claim->proof_, grant->evidence()); blob(claim->proof_, grant->lineage().evidence());
    blob(claim->proof_, grant->request_.producers->evidence()); blob(claim->proof_, grant->ticket_);
    Event e; e.op = Op::AdjudicationClaim; e.begin = grant->owner(); e.session = grant->lineage().original().context.session_id;
    e.predecessor = grant->lineage().original().adjudication_session; e.claim_resource = claim->resource_id;
    e.expected_sequence = grant->lineage().source()->sequence(); e.expected_head = grant->lineage().source()->head();
    e.credits = grant->lineage().resource_count() * 10 + grant->lineage().sessions().size() * 2 + 16; e.data = claim->proof_;
    for (const auto* prior : grant->lineage().sessions()) e.source_sessions.push_back(prior->context.session_id);
    std::sort(e.source_sessions.begin(), e.source_sessions.end());
    if (!impl_->invoke(ControlCleanupStorePoint::Commit, [this, &security, grant, now, e = std::move(e)](auto* error) {
        return security.cleanup_adjudication_current(*grant, now, error) && impl_->commit_original(e, error);
    }, error)) return {};
    return claim;
}
bool ControlCleanupJournal::adjudication_claim_current(const ControlCleanupAdjudicationClaim& claim) const {
    std::lock_guard guard(impl_->mutex);
    if (impl_->poisoned || claim.journal_.get() != this || claim.journal_owner_ != impl_->history_owner ||
        claim.lineage().source()->owner_ != impl_->history_owner) return false;
    const auto owner = impl_->state.find(claim.owner().session_id);
    if (owner == impl_->state.end() || owner->second.context != claim.owner() || owner->second.ended ||
        !owner->second.adjudication_session.empty() || owner->second.recovery_root != claim.lineage().original().context.session_id) return false;
    const auto r = std::find_if(owner->second.resources.begin(), owner->second.resources.end(), [](const auto& v) { return v.id == ControlCleanupAdjudicationClaim::resource_id; });
    if (r == owner->second.resources.end() || r->prepared != claim.proof_ || r->disposition != ControlCleanupDisposition::Open) return false;
    for (const auto* prior : claim.lineage().sessions()) {
        const auto found = impl_->state.find(prior->context.session_id);
        if (found == impl_->state.end() || found->second.context != prior->context || found->second.ended != prior->ended ||
            found->second.recovery_root != prior->recovery_root || found->second.adjudication_session != claim.owner().session_id ||
            found->second.resources != prior->resources) return false;
    }
    return true;
}
bool ControlCleanupJournal::finalize_adjudication_claim(ControlCleanupAdjudicationClaim& claim,
    HostSecurity& security, int64_t now, std::string* error) {
    if (error) error->clear();
    if (claim.journal_.get() != this || !claim.grant_ || claim.journal_owner_ != impl_->history_owner ||
        claim.lineage().source()->owner_ != impl_->history_owner)
        return fail(error, "finalization claim belongs to another original journal or source snapshot");
    Event event; event.op = Op::AdjudicationFinalize; event.session = claim.owner().session_id;
    return impl_->invoke(ControlCleanupStorePoint::Commit,
        [this, &claim, &security, now, event = std::move(event)](auto* error) mutable {
            if (!claim.current(security, now, error)) return false;
            Bytes proof;
            {
                std::lock_guard guard(impl_->mutex);
                if (impl_->poisoned || !adjudication_finalization_proof(impl_->state, event.session, proof, error))
                    return false;
            }
            event.data = std::move(proof);
            return impl_->commit_original(event, error);
        }, error);
}
bool ControlCleanupJournal::reconcile(std::string* error) {
    return impl_->invoke(ControlCleanupStorePoint::Reconcile,
        [this](auto* error) { return impl_->replay_original(error); }, error);
}

bool capture_control_cleanup_process(ControlCleanupContext& c, std::string* error) {
    if (error) error->clear();
    HANDLE raw = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) return win_fail(error, "cannot query cleanup process owner");
    Handle token(raw); DWORD size = 0; GetTokenInformation(raw, TokenUser, nullptr, 0, &size);
    Bytes buffer(size);
    if (!size || !GetTokenInformation(raw, TokenUser, buffer.data(), size, &size)) return win_fail(error, "cannot read cleanup owner SID");
    LPSTR sid = nullptr;
    if (!ConvertSidToStringSidA(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &sid)) return win_fail(error, "cannot format cleanup owner SID");
    std::string owner(sid); LocalFree(sid);
    const DWORD pid = GetCurrentProcessId(); DWORD session = 0; FILETIME created{}, exit{}, kernel{}, user{};
    if (!ProcessIdToSessionId(pid, &session) || !GetProcessTimes(GetCurrentProcess(), &created, &exit, &kernel, &user))
        return win_fail(error, "cannot capture cleanup process creation identity");
    c.store.owner_sid = std::move(owner); c.os_session_id = session; c.process_id = pid;
    c.process_created = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime; return true;
}
std::string generate_control_cleanup_id() {
    std::array<uint8_t, 16> bytes{};
    return secure_random(bytes.data(), bytes.size()) ? hex_encode(bytes.data(), bytes.size()) : std::string{};
}
} // namespace chast
