#pragma once

#include "chast/control_cleanup_journal.h"
#include "chast/control_cleanup_wallpaper.h"
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <openssl/sha.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <powrprof.h>

namespace chast::control_cleanup_detail {

inline bool application_resource_kind(ControlCleanupResourceKind kind) {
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

inline bool supported_zero_effect_exit_preparation(const ControlCleanupResource& resource) {
    if (resource.kind == ControlCleanupResourceKind::Input &&
        (resource.prepared == std::vector<uint8_t>{'C','I','P','1'} ||
         resource.prepared == std::vector<uint8_t>{'C','I','P','2'})) return true;
    const auto& prepared = resource.prepared;
    return application_resource_kind(resource.kind) && prepared.size() == 5 &&
        std::equal(prepared.begin(), prepared.begin() + 4, "CSP1") &&
        prepared[4] == static_cast<uint8_t>(resource.kind);
}

inline bool zero_effect_exit_source(const ControlCleanupResource& resource) {
    const bool no_effect_state = !resource.effect_pending && !resource.effect_not_submitted && !resource.effect_sequence &&
        resource.effect_intent.empty() && resource.effect_result.empty() && resource.retirement_evidence.empty() &&
        resource.disposition != ControlCleanupDisposition::Verified && resource.disposition != ControlCleanupDisposition::Abandoned;
    return no_effect_state && supported_zero_effect_exit_preparation(resource);
}

class ExitEvidenceReader {
public:
    explicit ExitEvidenceReader(const std::vector<uint8_t>& bytes) : bytes_(bytes) {}

    bool tag(const char* value) {
        if (remaining() < 4 || !std::equal(bytes_.begin() + at_, bytes_.begin() + at_ + 4, value)) return good_ = false;
        at_ += 4; return true;
    }
    uint64_t number(size_t width) {
        if (width > 8 || remaining() < width) { good_ = false; return 0; }
        uint64_t value = 0;
        for (size_t index = 0; index < width; ++index) value |= uint64_t(bytes_[at_++]) << (index * 8);
        return value;
    }
    std::string raw_string(size_t length) {
        if (remaining() < length) { good_ = false; return {}; }
        std::string value(bytes_.begin() + at_, bytes_.begin() + at_ + length); at_ += length;
        return value;
    }
    std::string text16(size_t maximum, bool allow_empty = false) {
        const auto length = number(2);
        if (!good_ || length > maximum || (!allow_empty && !length)) { good_ = false; return {}; }
        auto value = raw_string(static_cast<size_t>(length));
        if (value.find('\0') != std::string::npos) good_ = false;
        return value;
    }
    bool id32(std::string& value) {
        value = raw_string(32);
        return good_ && value.size() == 32 && std::all_of(value.begin(), value.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        });
    }
    bool done() const { return good_ && at_ == bytes_.size(); }
    bool good() const { return good_; }

private:
    size_t remaining() const { return at_ <= bytes_.size() ? bytes_.size() - at_ : 0; }
    const std::vector<uint8_t>& bytes_;
    size_t at_ = 0;
    bool good_ = true;
};

struct ExitThreadIdentity {
    uint32_t id = 0;
    uint64_t created = 0;
    std::string station, desktop;
};
inline bool read_thread(ExitEvidenceReader& reader, ExitThreadIdentity& thread) {
    thread.id = static_cast<uint32_t>(reader.number(4)); thread.created = reader.number(8);
    thread.station = reader.text16(1024); thread.desktop = reader.text16(1024);
    return reader.good() && thread.id && thread.created && !thread.station.empty() && !thread.desktop.empty();
}
inline bool same_thread(const ExitThreadIdentity& left, const ExitThreadIdentity& right) {
    return left.id == right.id && left.created == right.created && left.station == right.station && left.desktop == right.desktop;
}

struct ExitDesktopIdentity {
    uint32_t process = 0, session = 0;
    uint64_t created = 0;
    std::string sid, station, desktop;
};
inline bool read_desktop(ExitEvidenceReader& reader, ExitDesktopIdentity& desktop) {
    desktop.process = static_cast<uint32_t>(reader.number(4)); desktop.session = static_cast<uint32_t>(reader.number(4));
    desktop.created = reader.number(8); desktop.sid = reader.text16(512);
    desktop.station = reader.text16(512); desktop.desktop = reader.text16(512);
    return reader.good() && desktop.process && desktop.created && !desktop.sid.empty() &&
        !desktop.station.empty() && !desktop.desktop.empty();
}
inline bool same_desktop(const ExitDesktopIdentity& left, const ExitDesktopIdentity& right) {
    return left.process == right.process && left.session == right.session && left.created == right.created &&
        left.sid == right.sid && left.station == right.station && left.desktop == right.desktop;
}
inline bool desktop_matches(const ExitDesktopIdentity& desktop, const ControlCleanupContext& context) {
    return desktop.process == context.process_id && desktop.session == context.os_session_id &&
        desktop.created == context.process_created && desktop.sid == context.store.owner_sid;
}

struct WallpaperBaselineReference {
    std::string lease_id;
    std::string object_id;
    uint64_t resource_id = 0;
    ControlCleanupContext context;
};

inline bool decode_wallpaper_baseline_reference(const ControlCleanupResource& lease,
    const ControlCleanupContext& lease_context, WallpaperBaselineReference& reference) {
    if (lease.kind != ControlCleanupResourceKind::Wallpaper || lease.id < 64) return false;
    ExitEvidenceReader reader(lease.prepared);
    if (!reader.tag("CWS1") || reader.number(8) != 16 + static_cast<uint8_t>(lease.kind)) return false;
    reference.lease_id = reader.text16(32);
    reference.object_id = reader.text16(32);
    reference.resource_id = reader.number(8);
    auto& context = reference.context;
    context.store.host_id = reader.text16(1024);
    context.store.host_fingerprint = reader.text16(64);
    context.store.owner_sid = reader.text16(1024);
    context.runtime_id = reader.text16(32);
    context.session_id = reader.text16(32);
    context.connection_id = reader.number(8);
    context.subject = reader.text16(1024);
    const auto revision = reader.raw_string(context.revision.size());
    if (revision.size() == context.revision.size())
        std::copy(revision.begin(), revision.end(), context.revision.begin());
    context.policy_serial = reader.number(8);
    context.os_session_id = static_cast<uint32_t>(reader.number(4));
    context.process_id = static_cast<uint32_t>(reader.number(4));
    context.process_created = reader.number(8);
    const auto valid_id = [](const std::string& value) {
        return value.size() == 32 && std::all_of(value.begin(), value.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        });
    };
    return reader.done() && valid_id(reference.lease_id) && valid_id(reference.object_id) &&
        reference.lease_id != reference.object_id &&
        reference.resource_id && (context.session_id != lease_context.session_id || reference.resource_id != lease.id) &&
        context.store == lease_context.store && context.runtime_id == lease_context.runtime_id &&
        context.os_session_id == lease_context.os_session_id && context.process_id == lease_context.process_id &&
        context.process_created == lease_context.process_created;
}

inline bool wallpaper_baseline_resource_matches(const ControlCleanupResource& baseline,
    const WallpaperBaselineReference& reference) {
    if (baseline.kind != ControlCleanupResourceKind::Wallpaper || baseline.id != reference.resource_id) return false;
    ExitEvidenceReader reader(baseline.prepared);
    if (!reader.tag("CWL1") || reader.number(8) != 16 + static_cast<uint8_t>(baseline.kind)) return false;
    std::string object_id; ExitDesktopIdentity desktop;
    return reader.id32(object_id) && read_desktop(reader, desktop) && reader.done() &&
        object_id == reference.object_id && desktop.process == reference.context.process_id &&
        desktop.session == reference.context.os_session_id && desktop.created == reference.context.process_created &&
        desktop.sid == reference.context.store.owner_sid;
}

struct WallpaperBaselineRecoveryHistory {
    std::string object_id;
    ExitDesktopIdentity desktop;
    std::wstring baseline;
    bool removal_submitted = false;
    std::vector<uint8_t> digest;
};

inline void wallpaper_history_number(std::vector<uint8_t>& out, uint64_t value, unsigned width = 8) {
    for (unsigned n = 0; n < width; ++n) out.push_back(static_cast<uint8_t>(value >> (n * 8)));
}

inline bool wallpaper_baseline_recovery_history(const ControlCleanupResource& resource,
    const ControlCleanupSession& session, const std::vector<ControlCleanupRecord>& records,
    WallpaperBaselineRecoveryHistory& out) {
    out = {};
    if (resource.kind != ControlCleanupResourceKind::Wallpaper || resource.id < 64 ||
        resource.disposition == ControlCleanupDisposition::Verified ||
        resource.disposition == ControlCleanupDisposition::Abandoned || resource.effect_pending ||
        resource.effect_not_submitted || resource.retirement_evidence.size() || !resource.recovery_session.empty() ||
        !resource.effect_sequence || records.empty()) return false;

    ExitEvidenceReader prepared(resource.prepared);
    if (!prepared.tag("CWL1") || prepared.number(8) != 16 + static_cast<uint8_t>(resource.kind) ||
        !prepared.id32(out.object_id) || !read_desktop(prepared, out.desktop) || !prepared.done() ||
        out.desktop.process != session.context.process_id || out.desktop.session != session.context.os_session_id ||
        out.desktop.created != session.context.process_created || out.desktop.sid != session.context.store.owner_sid)
        return false;

    size_t at = 0;
    std::vector<uint8_t> last_intent, last_result_bytes;
    const auto next = [&](ControlCleanupRecordKind kind, uint64_t sequence, bool cleanup,
                          WallpaperApi api, const std::wstring& target, WallpaperResult* result) -> bool {
        if (at >= records.size()) return false;
        const auto& intent_record = records[at++];
        if (intent_record.resource != resource.id ||
            intent_record.kind != (cleanup ? ControlCleanupRecordKind::CleanupIntent : kind) ||
            intent_record.effect_sequence != sequence) return false;
        WallpaperIntent intent;
        if (!decode_control_cleanup_wallpaper_intent(intent_record.data, intent, nullptr) ||
            intent.object_id != out.object_id || intent.sequence != sequence || intent.api != api ||
            intent.cleanup != cleanup || intent.target != target ||
            intent.desktop.process_id != out.desktop.process || intent.desktop.os_session_id != out.desktop.session ||
            intent.desktop.process_created != out.desktop.created || intent.desktop.owner_sid != out.desktop.sid ||
            intent.desktop.window_station != out.desktop.station || intent.desktop.desktop != out.desktop.desktop)
            return false;
        last_intent = intent_record.data;
        if (at >= records.size()) return false;
        const auto& result_record = records[at++];
        if (result_record.kind != ControlCleanupRecordKind::Result || result_record.resource != resource.id ||
            result_record.effect_sequence != sequence) return false;
        WallpaperResult decoded;
        if (!decode_control_cleanup_wallpaper_result(result_record.data, decoded, nullptr) ||
            decoded.sequence != sequence || decoded.api != api) return false;
        last_result_bytes = result_record.data;
        if (result) *result = std::move(decoded);
        return true;
    };

    if (records[at].kind != ControlCleanupRecordKind::PrepareCleanup || records[at].resource != resource.id ||
        records[at].resource_kind != ControlCleanupResourceKind::Wallpaper || records[at].data != resource.prepared)
        return false;
    ++at;
    WallpaperResult capture;
    if (!next(ControlCleanupRecordKind::Intent, 1, false, WallpaperApi::Capture, {}, &capture)) return false;
    uint64_t expected_sequence = 1;
    if (capture.return_value && !capture.current.empty()) {
        out.baseline = capture.current;
        if (at < records.size() && records[at].kind == ControlCleanupRecordKind::Intent) {
            WallpaperResult remove;
            if (!next(ControlCleanupRecordKind::Intent, 2, false, WallpaperApi::Remove, {}, &remove)) return false;
            expected_sequence = 2; out.removal_submitted = true;
        }
    }
    if (at < records.size() && records[at].kind == ControlCleanupRecordKind::Retire) {
        if (records[at].resource != resource.id) return false;
        ++at;
    }
    if (at < records.size()) {
        if (!out.removal_submitted || !out.baseline.size()) return false;
        WallpaperResult query;
        if (!next(ControlCleanupRecordKind::CleanupIntent, ++expected_sequence, true, WallpaperApi::QueryCurrent, {}, &query)) return false;
        if (query.return_value && query.current.empty() && at < records.size()) {
            WallpaperResult restore;
            if (!next(ControlCleanupRecordKind::CleanupIntent, ++expected_sequence, true, WallpaperApi::Restore, out.baseline, &restore)) return false;
            if (restore.return_value && at < records.size()) {
                WallpaperResult verified;
                if (!next(ControlCleanupRecordKind::CleanupIntent, ++expected_sequence, true, WallpaperApi::QueryCurrent, {}, &verified)) return false;
            }
        }
    }
    if (at != records.size() || resource.effect_sequence != expected_sequence ||
        resource.effect_intent != last_intent || resource.effect_result != last_result_bytes)
        return false;
    if (resource.effect_sequence != records.back().effect_sequence) return false;
    WallpaperResult last_result_decoded;
    if (!decode_control_cleanup_wallpaper_result(resource.effect_result, last_result_decoded, nullptr) ||
        last_result_decoded.sequence != resource.effect_sequence) return false;

    std::vector<uint8_t> encoded{'C','W','H','B','1'};
    wallpaper_history_number(encoded, records.size(), 4);
    for (const auto& record : records) {
        wallpaper_history_number(encoded, record.sequence); wallpaper_history_number(encoded, static_cast<uint8_t>(record.kind), 1);
        wallpaper_history_number(encoded, record.resource); wallpaper_history_number(encoded, record.effect_sequence);
        wallpaper_history_number(encoded, record.cleanup_records); wallpaper_history_number(encoded, static_cast<uint8_t>(record.resource_kind), 1);
        wallpaper_history_number(encoded, record.data.size(), 4); encoded.insert(encoded.end(), record.data.begin(), record.data.end());
        encoded.insert(encoded.end(), record.previous.begin(), record.previous.end());
        encoded.insert(encoded.end(), record.digest.begin(), record.digest.end());
    }
    std::array<uint8_t, 32> digest{}; SHA256(encoded.data(), encoded.size(), digest.data());
    out.digest.assign(digest.begin(), digest.end());
    return true;
}

inline std::string wallpaper_baseline_key(const WallpaperBaselineReference& reference) {
    return reference.context.session_id + ":" + std::to_string(reference.resource_id) + ":" + reference.object_id;
}

inline bool wallpaper_baseline_for_lease(const ControlCleanupResource& lease,
    const ControlCleanupSession& lease_session, const std::vector<const ControlCleanupSession*>& sessions,
    WallpaperBaselineReference& reference, const ControlCleanupResource*& baseline) {
    baseline = nullptr;
    if (!decode_wallpaper_baseline_reference(lease, lease_session.context, reference) ||
        reference.context.subject != lease_session.context.subject) return false;
    const auto owner = std::find_if(sessions.begin(), sessions.end(), [&](const auto* candidate) {
        return candidate && candidate->context.session_id == reference.context.session_id &&
            candidate->context == reference.context;
    });
    if (owner == sessions.end()) return false;
    const auto found = std::find_if((*owner)->resources.begin(), (*owner)->resources.end(), [&](const auto& candidate) {
        return candidate.id == reference.resource_id;
    });
    if (found == (*owner)->resources.end() || found->disposition == ControlCleanupDisposition::Abandoned ||
        !wallpaper_baseline_resource_matches(*found, reference)) return false;
    baseline = &*found;
    return true;
}

// Expand the root claim scope through every shared Wallpaper baseline and all
// lease sessions that refer to it. A malformed CWS1 anywhere makes the shared
// pool inventory incomplete, so no Wallpaper dependency claim may proceed.
inline bool collect_adjudication_wallpaper_scope(const std::vector<const ControlCleanupSession*>& all,
    const std::string& root_id, std::vector<std::string>& complete_scope,
    std::vector<std::string>& transaction_scope, std::string* error) {
    complete_scope.clear(); transaction_scope.clear();
    const auto fail = [&](const char* message) { if (error) *error = message; return false; };
    std::map<std::string, const ControlCleanupSession*> sessions;
    for (const auto* session : all) {
        if (!session || !sessions.emplace(session->context.session_id, session).second)
            return fail("Wallpaper dependency inventory has a repeated or missing session identity");
    }
    const auto root_entry = sessions.find(root_id);
    if (root_entry == sessions.end() || !root_entry->second->recovery_root.empty() || root_entry->second->context.subject.empty())
        return fail("Wallpaper dependency inventory has no unambiguous original root");
    const auto& root = *root_entry->second;
    const auto predecessor = root.adjudication_session;

    std::set<std::string> transaction;
    transaction.insert(root_id);
    for (const auto& [id, session] : sessions) if (session->recovery_root == root_id) transaction.insert(id);
    for (const auto& id : transaction) {
        const auto* session = sessions.at(id);
        if (session->context.store != root.context.store || session->context.subject != root.context.subject ||
            session->recovery_root != (id == root_id ? std::string{} : root_id) ||
            session->adjudication_session != (id == predecessor ? std::string{} : predecessor))
            return fail("Wallpaper dependency inventory contains a foreign or differently fenced transaction session");
    }
    transaction_scope.assign(transaction.begin(), transaction.end());

    struct IndexedReference { std::string owner; WallpaperBaselineReference reference; };
    std::map<std::string, std::vector<IndexedReference>> references_by_baseline;
    bool malformed_reference = false;
    for (const auto* session : all) for (const auto& resource : session->resources) {
        if (resource.kind != ControlCleanupResourceKind::Wallpaper || resource.prepared.size() < 4 ||
            !std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CWS1")) continue;
        WallpaperBaselineReference reference;
        if (!decode_wallpaper_baseline_reference(resource, session->context, reference)) {
            malformed_reference = true; continue;
        }
        references_by_baseline[wallpaper_baseline_key(reference)].push_back({session->context.session_id, std::move(reference)});
    }

    std::set<std::string> selected = transaction;
    std::vector<std::string> pending(transaction.begin(), transaction.end());
    bool has_wallpaper_reference = false;
    for (size_t index = 0; index < pending.size(); ++index) {
        const auto* session = sessions.at(pending[index]);
        for (const auto& resource : session->resources) {
            if (resource.kind != ControlCleanupResourceKind::Wallpaper || resource.prepared.size() < 4 ||
                !std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CWS1")) continue;
            has_wallpaper_reference = true;
            if (malformed_reference) return fail("Wallpaper shared-baseline inventory contains an undecodable CWS1 reference");
            WallpaperBaselineReference reference;
            if (!decode_wallpaper_baseline_reference(resource, session->context, reference))
                return fail("Wallpaper lease has a malformed shared-baseline reference");
            const auto key = wallpaper_baseline_key(reference);
            const auto owners = references_by_baseline.find(key);
            const auto baseline_session = sessions.find(reference.context.session_id);
            if (owners == references_by_baseline.end() || baseline_session == sessions.end() ||
                baseline_session->second->context != reference.context)
                return fail("Wallpaper lease omits its exact baseline owner session");
            const auto baseline = std::find_if(baseline_session->second->resources.begin(), baseline_session->second->resources.end(),
                [&](const auto& candidate) { return candidate.id == reference.resource_id; });
            if (baseline == baseline_session->second->resources.end() ||
                !wallpaper_baseline_resource_matches(*baseline, reference))
                return fail("Wallpaper lease baseline object does not match its referenced session/resource");

            const auto add_dependency = [&](const std::string& id) {
                const auto found = sessions.find(id);
                if (found == sessions.end()) return false;
                const auto& candidate = *found->second;
                if (candidate.context.store != root.context.store || candidate.context.subject != root.context.subject ||
                    (!candidate.recovery_root.empty() && candidate.recovery_root != root_id) ||
                    (candidate.recovery_root.empty() && candidate.adjudication_session != predecessor &&
                     !candidate.adjudication_session.empty())) return false;
                if (selected.insert(id).second) pending.push_back(id);
                return true;
            };
            if (!add_dependency(reference.context.session_id))
                return fail("Wallpaper baseline owner crosses a subject, recovery-root or claim-fence boundary");
            for (const auto& owner : owners->second) {
                if (owner.reference.context != reference.context || !add_dependency(owner.owner))
                    return fail("a shared Wallpaper baseline has a foreign or conflicting lease owner");
            }
        }
    }
    if (has_wallpaper_reference && malformed_reference)
        return fail("Wallpaper shared-baseline inventory contains an undecodable CWS1 reference");
    complete_scope.push_back(root_id);
    for (const auto& id : selected) if (id != root_id) complete_scope.push_back(id);
    return true;
}

inline bool exact_application_scope_parent(const ControlCleanupSession& session, ControlCleanupResourceKind kind) {
    const auto parent_id = 16 + static_cast<uint8_t>(kind);
    const auto parent = std::find_if(session.resources.begin(), session.resources.end(), [parent_id](const auto& resource) {
        return resource.id == parent_id;
    });
    if (parent == session.resources.end() || parent->kind != kind ||
        parent->prepared != std::vector<uint8_t>{'C','S','P','1',static_cast<uint8_t>(kind)} ||
        parent->effect_sequence != 1 || parent->effect_intent != std::vector<uint8_t>{'C','S','I','1',static_cast<uint8_t>(kind)} ||
        parent->effect_not_submitted || parent->effect_pending == (parent->effect_result.size() != 0) ||
        (parent->effect_result.size() && parent->effect_result != std::vector<uint8_t>{'C','S','R','1',static_cast<uint8_t>(kind)}) ||
        parent->disposition == ControlCleanupDisposition::Abandoned) return false;
    return true;
}

inline bool application_scope_exit_source(const ControlCleanupResource& resource) {
    if (!application_resource_kind(resource.kind) || resource.id != 16 + static_cast<uint8_t>(resource.kind) ||
        resource.prepared != std::vector<uint8_t>{'C','S','P','1',static_cast<uint8_t>(resource.kind)} ||
        resource.effect_sequence != 1 || resource.effect_not_submitted ||
        resource.effect_intent != std::vector<uint8_t>{'C','S','I','1',static_cast<uint8_t>(resource.kind)} ||
        !resource.retirement_evidence.empty() || !resource.recovery_session.empty() ||
        (resource.disposition != ControlCleanupDisposition::Open && resource.disposition != ControlCleanupDisposition::Retiring))
        return false;
    if (resource.effect_pending) return resource.effect_result.empty();
    return resource.effect_result == std::vector<uint8_t>{'C','S','R','1',static_cast<uint8_t>(resource.kind)};
}

struct ApplicationScopeExitChildProof {
    const ControlCleanupResource* resource = nullptr;
    // role == 0 means the original source has its own terminal proof.
    // Nonzero role binds the exact CJR1 participant resolution.
    std::string participant_session;
    uint64_t participant_resource = 0;
    std::string binding_session;
    uint64_t binding_resource = 0;
    uint8_t role = 0;
    std::vector<uint8_t> terminal_proof;
};

inline std::vector<uint8_t> application_scope_resource_state(const ControlCleanupResource& resource) {
    std::vector<uint8_t> state{'C','J','S','1'};
    auto number = [&](uint64_t value, unsigned width = 8) {
        for (unsigned n = 0; n != width; ++n) state.push_back(static_cast<uint8_t>(value >> (n * 8)));
    };
    auto blob = [&](const std::vector<uint8_t>& value) {
        number(value.size(), 4); state.insert(state.end(), value.begin(), value.end());
    };
    auto text = [&](const std::string& value) {
        number(value.size(), 4);
        state.insert(state.end(), value.begin(), value.end());
    };
    number(resource.id); number(static_cast<uint8_t>(resource.kind), 1);
    number(static_cast<uint8_t>(resource.disposition), 1); number(resource.effect_pending, 1);
    number(resource.effect_not_submitted, 1); number(resource.effect_sequence);
    number(resource.cleanup_records_remaining); blob(resource.prepared); blob(resource.effect_intent);
    blob(resource.effect_result); blob(resource.retirement_evidence); text(resource.recovery_session);
    return state;
}

inline bool encode_application_scope_exit_preparation(const std::string& source_session,
    const ControlCleanupResource& parent, const std::vector<ApplicationScopeExitChildProof>& children,
    const std::vector<uint8_t>& producer_exit, std::vector<uint8_t>& output) {
    output.clear();
    if (source_session.size() != 32 || !application_scope_exit_source(parent) ||
        children.size() > UINT32_MAX || producer_exit.size() != 45 ||
        !std::equal(producer_exit.begin(), producer_exit.begin() + 4, "CPE1")) return false;
    output = {'C','S','P','2'};
    const auto number = [&](uint64_t value, unsigned width = 8) {
        for (unsigned n = 0; n != width; ++n) output.push_back(static_cast<uint8_t>(value >> (n * 8)));
    };
    const auto text = [&](const std::string& value) {
        number(value.size(), 4); output.insert(output.end(), value.begin(), value.end());
    };
    const auto digest = [&](const std::vector<uint8_t>& bytes) {
        std::array<uint8_t, SHA256_DIGEST_LENGTH> value{};
        SHA256(bytes.data(), bytes.size(), value.data()); output.insert(output.end(), value.begin(), value.end());
    };
    text(source_session); number(parent.id); digest(application_scope_resource_state(parent));
    number(children.size(), 4);
    uint64_t previous = 0;
    for (const auto& child : children) {
        if (!child.resource || !child.resource->id || child.resource->id == parent.id || child.resource->kind != parent.kind ||
            child.resource->id <= previous || child.terminal_proof.empty() ||
            child.resource->disposition == ControlCleanupDisposition::Abandoned) return false;
        previous = child.resource->id;
        if (!child.role) {
            if (child.resource->effect_pending || child.resource->disposition != ControlCleanupDisposition::Verified ||
                child.resource->retirement_evidence != child.terminal_proof ||
                !child.participant_session.empty() || child.participant_resource ||
                !child.binding_session.empty() || child.binding_resource) return false;
        } else if (child.participant_session.size() != 32 || !child.participant_resource ||
            child.binding_session.size() != 32 || !child.binding_resource) return false;
        number(child.resource->id); number(static_cast<uint8_t>(child.resource->kind), 1);
        digest(application_scope_resource_state(*child.resource)); number(child.role, 1);
        if (child.role) {
            text(child.participant_session); number(child.participant_resource);
            text(child.binding_session); number(child.binding_resource);
        }
        digest(child.terminal_proof);
    }
    number(producer_exit.size(), 4); output.insert(output.end(), producer_exit.begin(), producer_exit.end());
    return output.size() <= 32768;
}

inline std::vector<uint8_t> application_scope_exit_terminal(const std::vector<uint8_t>& preparation) {
    std::vector<uint8_t> terminal{'C','S','E','2'};
    std::array<uint8_t, SHA256_DIGEST_LENGTH> digest{};
    SHA256(preparation.data(), preparation.size(), digest.data());
    terminal.insert(terminal.end(), digest.begin(), digest.end()); return terminal;
}

inline bool first_power_create_not_submitted(const ControlCleanupResource& resource) {
    if (resource.kind != ControlCleanupResourceKind::Power) return false;
    ExitEvidenceReader preparation(resource.prepared); std::string prepared_id;
    if (!preparation.tag("CPL1") || preparation.number(8) != 16 + static_cast<uint8_t>(resource.kind) ||
        !preparation.id32(prepared_id)) return false;
    const auto keep_display = preparation.number(1), pointer_size = preparation.number(1);
    if (!preparation.done() || keep_display > 1 || (pointer_size != 4 && pointer_size != 8)) return false;

    ExitEvidenceReader intent(resource.effect_intent); std::string intent_id;
    if (!intent.tag("CPI1") || !intent.id32(intent_id)) return false;
    const auto sequence = intent.number(8), api = intent.number(1), requirement = intent.number(1);
    const auto handle = intent.number(8), context_version = intent.number(4), context_flags = intent.number(4);
    const auto cleanup = intent.number(1), reason_length = intent.number(2);
    const auto reason = intent.raw_string(static_cast<size_t>(reason_length));
    const auto expected_reason = "chast: an authenticated remote session is active [" + prepared_id + "]";
    return intent.done() && intent_id == prepared_id && sequence == 1 && api == 1 && requirement == 0 &&
        handle == 0 && context_version == POWER_REQUEST_CONTEXT_VERSION &&
        context_flags == POWER_REQUEST_CONTEXT_SIMPLE_STRING && cleanup == 0 && reason == expected_reason;
}

inline bool first_block_input_enable_not_submitted(const ControlCleanupResource& resource) {
    if (resource.kind != ControlCleanupResourceKind::BlockInput) return false;
    ExitEvidenceReader preparation(resource.prepared); std::string prepared_id; ExitThreadIdentity prepared_thread;
    if (!preparation.tag("CBL1") || preparation.number(8) != 16 + static_cast<uint8_t>(resource.kind) ||
        !preparation.id32(prepared_id) || !read_thread(preparation, prepared_thread) || !preparation.done()) return false;

    ExitEvidenceReader intent(resource.effect_intent); std::string intent_id; ExitThreadIdentity intent_thread;
    if (!intent.tag("CBI1") || !intent.id32(intent_id) || !read_thread(intent, intent_thread)) return false;
    const auto sequence = intent.number(8), block = intent.number(1), cleanup = intent.number(1);
    return intent.done() && intent_id == prepared_id && same_thread(intent_thread, prepared_thread) &&
        sequence == 1 && block == 1 && cleanup == 0;
}

inline bool first_wallpaper_capture_not_submitted(const ControlCleanupResource& resource,
    const ControlCleanupContext& context) {
    if (resource.kind != ControlCleanupResourceKind::Wallpaper) return false;
    ExitEvidenceReader preparation(resource.prepared); std::string prepared_id; ExitDesktopIdentity prepared_desktop;
    if (!preparation.tag("CWL1") || preparation.number(8) != 16 + static_cast<uint8_t>(resource.kind) ||
        !preparation.id32(prepared_id) || !read_desktop(preparation, prepared_desktop) || !preparation.done() ||
        !desktop_matches(prepared_desktop, context)) return false;

    ExitEvidenceReader intent(resource.effect_intent); std::string intent_id; ExitDesktopIdentity intent_desktop;
    if (!intent.tag("CWI1") || !intent.id32(intent_id) || !read_desktop(intent, intent_desktop)) return false;
    const auto sequence = intent.number(8), api = intent.number(1), cleanup = intent.number(1);
    const auto target_length = intent.number(2);
    return intent.done() && intent_id == prepared_id && same_desktop(intent_desktop, prepared_desktop) &&
        sequence == 1 && api == 1 && cleanup == 0 && target_length == 0;
}

inline bool wallpaper_lease_never_acquired_exit_source(const ControlCleanupResource& resource,
    const ControlCleanupSession& session, const std::vector<const ControlCleanupSession*>& sessions) {
    if (resource.kind != ControlCleanupResourceKind::Wallpaper ||
        resource.disposition != ControlCleanupDisposition::Retiring || resource.effect_pending ||
        !resource.retirement_evidence.empty() || !resource.recovery_session.empty() ||
        !exact_application_scope_parent(session, ControlCleanupResourceKind::Wallpaper)) return false;

    WallpaperBaselineReference reference;
    const ControlCleanupResource* baseline = nullptr;
    if (!wallpaper_baseline_for_lease(resource, session, sessions, reference, baseline)) return false;

    const bool untouched = resource.effect_sequence == 0 && !resource.effect_not_submitted &&
        resource.effect_intent.empty() && resource.effect_result.empty();
    if (untouched) return true;
    if (resource.effect_sequence != 1 || !resource.effect_not_submitted ||
        resource.effect_result != std::vector<uint8_t>{'C','I','V','1'} || resource.effect_intent.empty()) return false;

    ExitEvidenceReader intent(resource.effect_intent);
    if (!intent.tag("CWA1")) return false;
    const auto intent_lease = intent.text16(32), intent_baseline = intent.text16(32);
    const auto valid_id = [](const std::string& value) {
        return value.size() == 32 && std::all_of(value.begin(), value.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        });
    };
    if (!valid_id(intent_lease) || !valid_id(intent_baseline)) return false;
    const auto acquire = intent.number(1), count = intent.number(8), generation = intent.number(8);
    return intent.done() && intent_lease == reference.lease_id && intent_baseline == reference.object_id &&
        acquire == 1 && count == 0 && generation == 1;
}

// A successful first lease acquisition is process-local counter state, not a
// wallpaper API effect. Once that exact producer process is observed exited,
// the lease object cannot remain live. This settles only the CWS1 lease; the
// related CWL1 baseline still needs its own live-state restoration proof.
inline bool wallpaper_lease_acquired_exit_source(const ControlCleanupResource& resource,
    const ControlCleanupSession& session, const std::vector<const ControlCleanupSession*>& sessions) {
    if (resource.kind != ControlCleanupResourceKind::Wallpaper || resource.id < 64 ||
        (resource.disposition != ControlCleanupDisposition::Open && resource.disposition != ControlCleanupDisposition::Retiring) ||
        resource.effect_pending || resource.effect_not_submitted || resource.effect_sequence != 1 ||
        resource.effect_intent.empty() || resource.effect_result.empty() || !resource.retirement_evidence.empty() ||
        !resource.recovery_session.empty() || !exact_application_scope_parent(session, ControlCleanupResourceKind::Wallpaper)) return false;

    WallpaperBaselineReference reference;
    const ControlCleanupResource* baseline = nullptr;
    if (!wallpaper_baseline_for_lease(resource, session, sessions, reference, baseline)) return false;

    ExitEvidenceReader intent(resource.effect_intent);
    if (!intent.tag("CWA1")) return false;
    const auto intent_lease = intent.text16(32), intent_baseline = intent.text16(32);
    const auto acquire = intent.number(1), before = intent.number(8), generation = intent.number(8);
    if (!intent.done() || intent_lease != reference.lease_id || intent_baseline != reference.object_id || acquire != 1 ||
        before == UINT64_MAX || !generation) return false;

    ExitEvidenceReader result(resource.effect_result);
    if (!result.tag("CWB1")) return false;
    const auto result_acquire = result.number(1), result_before = result.number(8);
    const auto after = result.number(8), result_generation = result.number(8);
    return result.done() && result_acquire == 1 && result_before == before && after == before + 1 &&
        result_generation == generation;
}

// A successful release is terminal only when the complete single-session
// lease history proves its matching first acquisition and exact counter
// decrement. The baseline remains a separate recovery obligation.
inline bool wallpaper_lease_released_exit_source(const ControlCleanupResource& resource,
    const ControlCleanupSession& session, const std::vector<ControlCleanupRecord>& records,
    const std::vector<const ControlCleanupSession*>& sessions, std::vector<uint8_t>& history_digest) {
    history_digest.clear();
    if (resource.kind != ControlCleanupResourceKind::Wallpaper || resource.id < 64 ||
        resource.disposition != ControlCleanupDisposition::Retiring || resource.effect_pending ||
        resource.effect_not_submitted || resource.effect_sequence != 2 || resource.effect_intent.empty() ||
        resource.effect_result.empty() || !resource.retirement_evidence.empty() || !resource.recovery_session.empty() ||
        !exact_application_scope_parent(session, ControlCleanupResourceKind::Wallpaper)) return false;

    WallpaperBaselineReference reference;
    const ControlCleanupResource* baseline = nullptr;
    if (!wallpaper_baseline_for_lease(resource, session, sessions, reference, baseline)) return false;

    std::vector<ControlCleanupRecord> history;
    for (const auto& entry : records) if (entry.resource == resource.id &&
        entry.kind != ControlCleanupRecordKind::Begin && entry.kind != ControlCleanupRecordKind::End) {
        if (history.size() == 6) return false;
        history.push_back(entry);
    }
    if (history.size() != 6 || history[0].kind != ControlCleanupRecordKind::PrepareCleanup ||
        history[0].resource_kind != ControlCleanupResourceKind::Wallpaper || history[0].data != resource.prepared ||
        history[1].kind != ControlCleanupRecordKind::Intent || history[1].effect_sequence != 1 ||
        history[2].kind != ControlCleanupRecordKind::Result || history[2].effect_sequence != 1 ||
        history[3].kind != ControlCleanupRecordKind::Retire ||
        history[4].kind != ControlCleanupRecordKind::CleanupIntent || history[4].effect_sequence != 2 ||
        history[5].kind != ControlCleanupRecordKind::Result || history[5].effect_sequence != 2) return false;

    ExitEvidenceReader acquire_intent(history[1].data);
    if (!acquire_intent.tag("CWA1")) return false;
    const auto acquire_lease = acquire_intent.text16(32), acquire_baseline = acquire_intent.text16(32);
    const auto acquire = acquire_intent.number(1), acquire_before = acquire_intent.number(8);
    const auto acquire_generation = acquire_intent.number(8);
    if (!acquire_intent.done() || acquire_lease != reference.lease_id || acquire_baseline != reference.object_id ||
        acquire != 1 || acquire_before != 0 || acquire_generation != 1) return false;
    ExitEvidenceReader acquire_result(history[2].data);
    if (!acquire_result.tag("CWB1")) return false;
    const auto acquire_return = acquire_result.number(1), acquire_result_before = acquire_result.number(8);
    const auto acquire_after = acquire_result.number(8), acquire_result_generation = acquire_result.number(8);
    if (!acquire_result.done() || acquire_return != 1 || acquire_result_before != 0 || acquire_after != 1 ||
        acquire_result_generation != acquire_generation) return false;

    ExitEvidenceReader release_intent(history[4].data);
    if (!release_intent.tag("CWA1")) return false;
    const auto release_lease = release_intent.text16(32), release_baseline = release_intent.text16(32);
    const auto release = release_intent.number(1), release_before = release_intent.number(8);
    const auto release_generation = release_intent.number(8);
    if (!release_intent.done() || release_lease != reference.lease_id || release_baseline != reference.object_id ||
        release != 0 || !release_before || release_generation <= acquire_generation) return false;
    ExitEvidenceReader release_result(history[5].data);
    if (!release_result.tag("CWB1")) return false;
    const auto release_return = release_result.number(1), release_result_before = release_result.number(8);
    const auto release_after = release_result.number(8), release_result_generation = release_result.number(8);
    if (!release_result.done() || release_return != 0 || release_result_before != release_before ||
        release_after != release_before - 1 || release_result_generation != release_generation ||
        resource.effect_intent != history[4].data || resource.effect_result != history[5].data) return false;

    std::vector<uint8_t> encoded{'C','W','H','1'};
    const auto append_number = [&](uint64_t value, unsigned width = 8) {
        for (unsigned n = 0; n < width; ++n) encoded.push_back(static_cast<uint8_t>(value >> (n * 8)));
    };
    append_number(history.size(), 4);
    for (const auto& record : history) {
        append_number(record.sequence); append_number(static_cast<uint8_t>(record.kind), 1);
        append_number(record.resource); append_number(record.effect_sequence); append_number(record.cleanup_records);
        append_number(static_cast<uint8_t>(record.resource_kind), 1);
        append_number(record.data.size(), 4); encoded.insert(encoded.end(), record.data.begin(), record.data.end());
        encoded.insert(encoded.end(), record.previous.begin(), record.previous.end());
        encoded.insert(encoded.end(), record.digest.begin(), record.digest.end());
    }
    std::array<uint8_t, 32> digest{};
    SHA256(encoded.data(), encoded.size(), digest.data());
    history_digest.assign(digest.begin(), digest.end());
    return true;
}

// A release intent with no result is never rewritten as success or
// NotSubmitted. Once the producer is proven gone and its exact baseline has
// a separately replayable successor proof, a different participant may settle
// only the now-dead process-local lease owner.
inline bool wallpaper_lease_pending_release_exit_source(const ControlCleanupResource& resource,
    const ControlCleanupSession& session, const std::vector<ControlCleanupRecord>& records,
    const std::vector<const ControlCleanupSession*>& sessions, std::vector<uint8_t>& history_digest,
    WallpaperBaselineReference& reference, const ControlCleanupResource*& baseline) {
    history_digest.clear(); baseline = nullptr; reference = {};
    if (resource.kind != ControlCleanupResourceKind::Wallpaper || resource.id < 64 ||
        resource.disposition != ControlCleanupDisposition::Retiring || !resource.effect_pending ||
        resource.effect_not_submitted || resource.effect_sequence != 2 || resource.effect_intent.empty() ||
        !resource.effect_result.empty() || !resource.retirement_evidence.empty() || !resource.recovery_session.empty() ||
        !exact_application_scope_parent(session, ControlCleanupResourceKind::Wallpaper) ||
        !wallpaper_baseline_for_lease(resource, session, sessions, reference, baseline)) return false;

    std::vector<ControlCleanupRecord> history;
    for (const auto& entry : records) if (entry.resource == resource.id &&
        entry.kind != ControlCleanupRecordKind::Begin && entry.kind != ControlCleanupRecordKind::End) {
        if (history.size() == 5) return false;
        history.push_back(entry);
    }
    if (history.size() != 5 || history[0].kind != ControlCleanupRecordKind::PrepareCleanup ||
        history[0].resource_kind != ControlCleanupResourceKind::Wallpaper || history[0].data != resource.prepared ||
        history[1].kind != ControlCleanupRecordKind::Intent || history[1].effect_sequence != 1 ||
        history[2].kind != ControlCleanupRecordKind::Result || history[2].effect_sequence != 1 ||
        history[3].kind != ControlCleanupRecordKind::Retire ||
        history[4].kind != ControlCleanupRecordKind::CleanupIntent || history[4].effect_sequence != 2 ||
        history[4].data != resource.effect_intent) return false;

    ExitEvidenceReader acquire_intent(history[1].data);
    if (!acquire_intent.tag("CWA1")) return false;
    const auto acquire_lease = acquire_intent.text16(32), acquire_baseline = acquire_intent.text16(32);
    const auto acquire = acquire_intent.number(1), acquire_before = acquire_intent.number(8);
    const auto acquire_generation = acquire_intent.number(8);
    if (!acquire_intent.done() || acquire_lease != reference.lease_id || acquire_baseline != reference.object_id ||
        acquire != 1 || acquire_before == UINT64_MAX || !acquire_generation) return false;
    ExitEvidenceReader acquire_result(history[2].data);
    if (!acquire_result.tag("CWB1")) return false;
    const auto acquire_return = acquire_result.number(1), acquire_result_before = acquire_result.number(8);
    const auto acquire_after = acquire_result.number(8), acquire_result_generation = acquire_result.number(8);
    if (!acquire_result.done() || acquire_return != 1 || acquire_result_before != acquire_before ||
        acquire_after != acquire_before + 1 || acquire_result_generation != acquire_generation) return false;

    ExitEvidenceReader release_intent(history[4].data);
    if (!release_intent.tag("CWA1")) return false;
    const auto release_lease = release_intent.text16(32), release_baseline = release_intent.text16(32);
    const auto release = release_intent.number(1), release_before = release_intent.number(8);
    const auto release_generation = release_intent.number(8);
    if (!release_intent.done() || release_lease != reference.lease_id || release_baseline != reference.object_id ||
        release != 0 || !release_before || release_generation <= acquire_generation) return false;

    std::vector<uint8_t> encoded{'C','W','H','U','1'};
    const auto append_number = [&](uint64_t value, unsigned width = 8) {
        for (unsigned n = 0; n < width; ++n) encoded.push_back(static_cast<uint8_t>(value >> (n * 8)));
    };
    append_number(history.size(), 4);
    for (const auto& record : history) {
        append_number(record.sequence); append_number(static_cast<uint8_t>(record.kind), 1);
        append_number(record.resource); append_number(record.effect_sequence); append_number(record.cleanup_records);
        append_number(static_cast<uint8_t>(record.resource_kind), 1);
        append_number(record.data.size(), 4); encoded.insert(encoded.end(), record.data.begin(), record.data.end());
        encoded.insert(encoded.end(), record.previous.begin(), record.previous.end());
        encoded.insert(encoded.end(), record.digest.begin(), record.digest.end());
    }
    std::array<uint8_t, 32> digest{}; SHA256(encoded.data(), encoded.size(), digest.data());
    history_digest.assign(digest.begin(), digest.end());
    return true;
}

inline bool persisted_first_effect_not_submitted_exit_source(const ControlCleanupResource& resource,
    const ControlCleanupSession& session) {
    if (resource.disposition != ControlCleanupDisposition::Retiring || resource.effect_pending ||
        !resource.effect_not_submitted || resource.effect_sequence != 1 ||
        resource.effect_result != std::vector<uint8_t>{'C','I','V','1'} || resource.effect_intent.empty() ||
        !resource.retirement_evidence.empty() || !resource.recovery_session.empty()) return false;
    if (!exact_application_scope_parent(session, resource.kind)) return false;
    return first_power_create_not_submitted(resource) || first_block_input_enable_not_submitted(resource) ||
        first_wallpaper_capture_not_submitted(resource, session.context);
}

} // namespace chast::control_cleanup_detail
