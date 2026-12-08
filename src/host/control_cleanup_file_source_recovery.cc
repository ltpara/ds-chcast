#include "chast/control_cleanup_file_source_recovery.h"
#include "chast/control_cleanup_file_history.h"
#include "chast/host_security.h"
#include <openssl/sha.h>
#include <algorithm>
#include <mutex>
#include <set>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;

bool fail(std::string* error, const std::string& message) {
    if (error) *error = message;
    return false;
}
void number(Bytes& out, uint64_t value, unsigned width = 8) {
    for (unsigned n = 0; n != width; ++n) out.push_back(static_cast<uint8_t>(value >> (8 * n)));
}
void text(Bytes& out, const std::string& value) {
    number(out, value.size(), 4); out.insert(out.end(), value.begin(), value.end());
}
void hash(Bytes& out, const Bytes& value) {
    std::array<uint8_t, 32> digest{};
    SHA256(value.data(), value.size(), digest.data());
    out.insert(out.end(), digest.begin(), digest.end());
}
bool tag(const Bytes& value, const char* prefix) {
    return value.size() >= 4 && std::equal(value.begin(), value.begin() + 4, prefix);
}
uint32_t u32_at(const Bytes& value, size_t offset) {
    return uint32_t(value[offset]) | (uint32_t(value[offset + 1]) << 8) |
        (uint32_t(value[offset + 2]) << 16) | (uint32_t(value[offset + 3]) << 24);
}
uint64_t u64_at(const Bytes& value, size_t offset) {
    uint64_t result = 0;
    for (unsigned index = 0; index != 8; ++index) result |= uint64_t(value[offset + index]) << (8 * index);
    return result;
}
bool valid_exit_observation(const Bytes& evidence, const ControlCleanupContext& original) {
    if (evidence.size() != 45 || !tag(evidence, "CPE1") || evidence[4] < 1 || evidence[4] > 3 ||
        u32_at(evidence, 5) != original.process_id || u64_at(evidence, 9) != original.process_created ||
        u32_at(evidence, 17) != original.os_session_id) return false;
    const auto status = u32_at(evidence, 21);
    const auto queried_created = u64_at(evidence, 25);
    const auto queried_exited = u64_at(evidence, 33);
    const auto wait = u32_at(evidence, 41);
    if (evidence[4] == 1) return status == 0 && queried_created == original.process_created && queried_exited && wait == 0;
    if (evidence[4] == 2) return status == 0 && queried_created && queried_created != original.process_created && wait == UINT32_MAX;
    return status == UINT32_C(0xc000000b) && !queried_created && !queried_exited && wait == UINT32_MAX;
}
bool same_terminal_except_exit(const Bytes& prior, const Bytes& expected, const ControlCleanupContext& original) {
    if (!tag(prior, "CSR2") || !tag(expected, "CSR2") || prior.size() < 4 + 4 || expected.size() < 4 + 4) return false;
    const auto prior_text = u32_at(prior, 4), expected_text = u32_at(expected, 4);
    if (prior_text != expected_text || prior_text > prior.size() - 8 || expected_text > expected.size() - 8) return false;
    const size_t prior_blob_size_at = 8 + prior_text + 8 + 32;
    const size_t expected_blob_size_at = 8 + expected_text + 8 + 32;
    if (prior_blob_size_at + 4 > prior.size() || expected_blob_size_at + 4 > expected.size() ||
        !std::equal(prior.begin(), prior.begin() + prior_blob_size_at, expected.begin()) ||
        u32_at(prior, prior_blob_size_at) != 45 || u32_at(expected, expected_blob_size_at) != 45) return false;
    const size_t prior_exit = prior_blob_size_at + 4, expected_exit = expected_blob_size_at + 4;
    const Bytes prior_observation(prior.begin() + prior_exit, prior.begin() + prior_exit + 45);
    const Bytes expected_observation(expected.begin() + expected_exit, expected.begin() + expected_exit + 45);
    if (!valid_exit_observation(prior_observation, original) || !valid_exit_observation(expected_observation, original)) return false;
    const size_t prior_suffix = prior_exit + 45, expected_suffix = expected_exit + 45;
    return prior.size() - prior_suffix == expected.size() - expected_suffix &&
        std::equal(prior.begin() + prior_suffix, prior.end(), expected.begin() + expected_suffix);
}
Bytes stable_exit(const ControlCleanupProducerExit& exit) {
    Bytes result = exit.evidence();
    if (result.size() > 45) result.resize(45);
    return result;
}
Bytes source_history_key(const ControlCleanupResourceHistory& source) {
    Bytes result{'C','S','H','1'};
    text(result, source.context().session_id); number(result, source.resource_id());
    number(result, static_cast<uint8_t>(source.resource().kind), 1);
    number(result, static_cast<uint8_t>(source.resource().disposition), 1); number(result, source.resource().effect_sequence);
    number(result, source.resource().effect_pending, 1); number(result, source.resource().effect_not_submitted, 1);
    number(result, source.resource().cleanup_records_remaining);
    number(result, source.resource().prepared.size(), 4); result.insert(result.end(), source.resource().prepared.begin(), source.resource().prepared.end());
    number(result, source.resource().effect_intent.size(), 4); result.insert(result.end(), source.resource().effect_intent.begin(), source.resource().effect_intent.end());
    number(result, source.resource().effect_result.size(), 4); result.insert(result.end(), source.resource().effect_result.begin(), source.resource().effect_result.end());
    number(result, source.resource().retirement_evidence.size(), 4); result.insert(result.end(), source.resource().retirement_evidence.begin(), source.resource().retirement_evidence.end());
    number(result, source.records().size(), 4);
    for (const auto& record : source.records()) {
        number(result, record.sequence); number(result, record.effect_sequence);
        number(result, static_cast<uint8_t>(record.kind), 1); hash(result, record.data);
    }
    return result;
}
Bytes native_preparation(const ControlCleanupFileHistory& history, uint64_t participant) {
    const auto& source = history.original();
    Bytes result{'C','F','X','2'}; number(result, participant);
    number(result, source.context().session_id.size(), 2);
    result.insert(result.end(), source.context().session_id.begin(), source.context().session_id.end());
    number(result, source.resource_id());
    number(result, history.directory(), 1); hash(result, source.resource().prepared);
    Bytes records; number(records, source.records().size());
    for (const auto& record : source.records()) {
        number(records, record.sequence); number(records, record.effect_sequence);
        number(records, static_cast<uint8_t>(record.kind), 1); hash(records, record.data);
    }
    hash(result, records); return result;
}
Bytes group_preparation(const ControlCleanupFileHistory& history, uint64_t participant) {
    Bytes result{'C','S','R','1'}; number(result, participant);
    text(result, history.original().context().session_id); number(result, history.original().resource_id());
    hash(result, source_history_key(history.original()));
    number(result, history.source_resources().size(), 4);
    for (const auto& source : history.source_resources()) hash(result, source_history_key(*source));
    return result;
}
bool unknown_source_effect(const ControlCleanupFileHistory& history) {
    if (history.original().resource().effect_pending ||
        history.original().resource().disposition == ControlCleanupDisposition::Abandoned) return true;
    return std::any_of(history.source_resources().begin(), history.source_resources().end(), [](const auto& source) {
        return source->resource().effect_pending || source->resource().disposition == ControlCleanupDisposition::Abandoned;
    });
}
Bytes group_terminal(const ControlCleanupFileHistory& history, const Bytes& producer_exit,
    const Bytes& native_terminal, bool unknown) {
    Bytes result{'C','S','R','2'};
    text(result, history.original().context().session_id); number(result, history.original().resource_id());
    hash(result, source_history_key(history.original()));
    number(result, producer_exit.size(), 4); result.insert(result.end(), producer_exit.begin(), producer_exit.end());
    number(result, native_terminal.size(), 4); result.insert(result.end(), native_terminal.begin(), native_terminal.end());
    number(result, unknown, 1); number(result, history.source_resources().size(), 4);
    for (const auto& source : history.source_resources()) {
        number(result, source->resource_id());
        hash(result, source_history_key(*source));
    }
    return result;
}
} // namespace

struct ControlCleanupFileSourceRecovery::Impl {
    struct Entry {
        std::shared_ptr<const ControlCleanupFileHistory> history;
        std::shared_ptr<ControlCleanupFileAdjudication> native;
        uint64_t native_participant = 0, group_participant = 0;
        Bytes group_prepared, group_terminal;
        bool unknown = false, group_terminal_state = false, group_verified = false;
        bool prior_blocked = false;
        std::string error;
    };
    std::shared_ptr<ControlCleanupAdjudicationClaim> claim;
    std::shared_ptr<HostSecurity> security;
    std::function<int64_t()> clock;
    std::vector<Entry> entries;
    mutable std::mutex mutex;
    ControlCleanupFileSourceRecoveryStatus last;

    std::optional<ControlCleanupResource> current_resource(uint64_t id) const {
        for (const auto& session : claim->journal()->sessions()) if (session.context == claim->owner())
            for (const auto& resource : session.resources) if (resource.id == id) return resource;
        return std::nullopt;
    }
    Bytes producer_for(const ControlCleanupContext& context) const {
        for (const auto& exit : claim->producer_observation().exits())
            if (exit && exit->original() == context && exit->matches(context)) return stable_exit(*exit);
        return {};
    }
    bool prepare_group(Entry& entry, std::string* error) {
        const auto current = current_resource(entry.group_participant);
        if (current) {
            if (current->prepared != entry.group_prepared)
                return fail(error, "CFO6 recovery participant preparation conflicts with its sealed source");
            return true;
        }
        if (!claim->current(*security, clock(), error)) return false;
        return claim->journal()->prepare_with_cleanup(claim->owner().session_id, entry.group_participant,
            ControlCleanupResourceKind::FileSource, entry.group_prepared, 16, error);
    }
    bool settle_group(Entry& entry, std::string* error) {
        const auto native = entry.native->status();
        if (!native.cleaned || !native.resolved || entry.native->evidence().empty())
            return fail(error, "CFO6 source participant waits for an independently inspected and closed source owner");
        const auto exited = producer_for(entry.history->original().context());
        if (!valid_exit_observation(exited, entry.history->original().context()))
            return fail(error, "CFO6 source participant has no exact original producer exit observation");
        entry.unknown = unknown_source_effect(*entry.history);
        entry.group_terminal = group_terminal(*entry.history, exited, entry.native->evidence(), entry.unknown);
        const auto record_resolution = [&] {
            if (entry.unknown) return true;
            const auto& source = entry.history->original();
            if (!claim->record_resolved_resource(source.context().session_id, source.resource_id(),
                entry.group_participant, source.context().session_id, source.resource_id(), 12, error)) return false;
            for (const auto& member : entry.history->source_resources()) if (!claim->record_resolved_resource(
                member->context().session_id, member->resource_id(), entry.group_participant,
                source.context().session_id, source.resource_id(), 12, error)) return false;
            return true;
        };
        if (!prepare_group(entry, error)) return false;

        Bytes inherited_terminal;
        const auto expected_disposition = entry.unknown ? ControlCleanupDisposition::Abandoned : ControlCleanupDisposition::Verified;
        for (const auto* prior : claim->lineage().sessions()) {
            if (prior->context.session_id == claim->owner().session_id) continue;
            for (const auto& resource : prior->resources) {
                if (resource.id != entry.group_participant) continue;
                if (resource.prepared != entry.group_prepared)
                    return fail(error, "predecessor CFO6 participant is bound to another source history");
                if (resource.disposition == ControlCleanupDisposition::Verified ||
                    resource.disposition == ControlCleanupDisposition::Abandoned) {
                    if (resource.disposition != expected_disposition ||
                        !same_terminal_except_exit(resource.retirement_evidence, entry.group_terminal,
                            entry.history->original().context()))
                        return fail(error, "predecessor CFO6 terminal outcome conflicts with exact exit or source evidence");
                    if (inherited_terminal.empty()) inherited_terminal = resource.retirement_evidence;
                } else if (resource.disposition != ControlCleanupDisposition::Open || resource.effect_sequence ||
                    resource.effect_pending || resource.effect_not_submitted || !resource.effect_intent.empty() ||
                    !resource.effect_result.empty() || !resource.retirement_evidence.empty()) {
                    return fail(error, "predecessor CFO6 participant has an unresolved native effect");
                }
            }
        }
        auto saved = current_resource(entry.group_participant);
        if (!saved || saved->prepared != entry.group_prepared)
            return fail(error, "CFO6 recovery participant disappeared after preparation");
        if (saved->disposition == ControlCleanupDisposition::Verified || saved->disposition == ControlCleanupDisposition::Abandoned) {
            if (saved->disposition != expected_disposition ||
                !same_terminal_except_exit(saved->retirement_evidence, entry.group_terminal,
                    entry.history->original().context()))
                return fail(error, "CFO6 recovery terminal evidence changed after restart");
            entry.group_terminal_state = true;
            entry.group_verified = saved->disposition == ControlCleanupDisposition::Verified;
            return !entry.group_verified || record_resolution();
        }
        if (saved->disposition == ControlCleanupDisposition::Open &&
            !claim->journal()->retire(claim->owner().session_id, entry.group_participant, error)) return false;
        const auto terminal = inherited_terminal.empty() ? entry.group_terminal : inherited_terminal;
        const auto publish = [&] {
            return entry.unknown ? claim->journal()->abandon(claim->owner().session_id, entry.group_participant,
                terminal, error) : claim->journal()->verify(claim->owner().session_id,
                entry.group_participant, terminal, error);
        };
        if (!publish()) {
            const auto done = current_resource(entry.group_participant);
            const auto expected = entry.unknown ? ControlCleanupDisposition::Abandoned : ControlCleanupDisposition::Verified;
            if (!done || done->disposition != expected || done->retirement_evidence != terminal) return false;
        }
        entry.group_terminal_state = true; entry.group_verified = !entry.unknown;
        return !entry.group_verified || record_resolution();
    }
    void set_status(bool current) {
        ControlCleanupFileSourceRecoveryStatus result; result.sources = entries.size(); result.source_current = current;
        for (const auto& entry : entries) {
            const auto native = entry.native ? entry.native->status() : ControlCleanupFileAdjudicationStatus{};
            result.inspected += native.inspected;
            result.cleaned += native.cleaned;
            if (entry.unknown) ++result.unknown;
            if (!native.cleaned || !native.resolved || !entry.group_terminal_state || !entry.group_verified) {
                ++result.pending; result.pending_resources.push_back(entry.history->original().resource_id());
                if (!entry.error.empty()) ++result.blocked;
            } else ++result.resolved;
            if (result.error.empty() && !entry.error.empty()) result.error = entry.error;
        }
        result.complete = result.source_current && result.pending == 0 && result.unknown == 0;
        last = std::move(result);
    }
};

ControlCleanupFileSourceRecovery::ControlCleanupFileSourceRecovery(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ControlCleanupFileSourceRecovery::~ControlCleanupFileSourceRecovery() = default;

std::shared_ptr<ControlCleanupFileSourceRecovery> ControlCleanupFileSourceRecovery::allocate(
    std::shared_ptr<ControlCleanupAdjudicationClaim> claim, std::shared_ptr<HostSecurity> security,
    std::function<int64_t()> clock, std::string* error) {
    if (error) error->clear();
    if (!claim || !security || !clock || !claim->current(*security, clock(), error)) {
        if (error && error->empty()) *error = "CFO6 recovery needs a current whole-transaction adjudication claim";
        return {};
    }
    auto impl = std::make_unique<Impl>(); impl->claim = std::move(claim);
    impl->security = std::move(security); impl->clock = std::move(clock);
    const auto lineage = impl->claim->lineage_handle();
    std::set<uint64_t> participant_ids;
    for (const auto* session : lineage->sessions()) for (const auto& resource : session->resources) {
        if (resource.kind != ControlCleanupResourceKind::FileSource || !tag(resource.prepared, "CFO6")) continue;
        Impl::Entry entry;
        entry.history = ControlCleanupFileHistory::read(lineage, session->context.session_id, resource.id, error);
        if (!entry.history || !entry.history->preparation().source_binding || entry.history->source_resources().size() != 5) return {};
        entry.native_participant = ControlCleanupAdjudicationClaim::participant_resource_id(
            session->context.session_id, resource.id, 11);
        entry.group_participant = ControlCleanupAdjudicationClaim::participant_resource_id(
            session->context.session_id, resource.id, 12);
        if (entry.native_participant == entry.group_participant || entry.native_participant <= 64 || entry.group_participant <= 64 ||
            !participant_ids.insert(entry.native_participant).second || !participant_ids.insert(entry.group_participant).second) {
            if (error) *error = "CFO6 recovery participant identifiers collide or are reserved";
            return {};
        }
        const auto expected_native = native_preparation(*entry.history, entry.native_participant);
        for (const auto* prior : lineage->sessions()) if (prior->context.session_id != impl->claim->owner().session_id)
            for (const auto& prior_resource : prior->resources) if (prior_resource.id == entry.native_participant) {
                if (prior_resource.prepared != expected_native) {
                    if (error) *error = "predecessor native CFO6 participant preparation conflicts with the sealed source";
                    return {};
                }
                if (prior_resource.disposition == ControlCleanupDisposition::Abandoned ||
                    (prior_resource.disposition != ControlCleanupDisposition::Open && prior_resource.disposition != ControlCleanupDisposition::Verified) ||
                    (prior_resource.disposition == ControlCleanupDisposition::Open && (prior_resource.effect_sequence || prior_resource.effect_pending ||
                        prior_resource.effect_not_submitted || !prior_resource.effect_intent.empty() || !prior_resource.effect_result.empty()))) {
                    if (error) *error = "predecessor native CFO6 participant has no reusable terminal proof";
                    return {};
                }
            }
        entry.group_prepared = group_preparation(*entry.history, entry.group_participant);
        for (const auto* prior : lineage->sessions()) if (prior->context.session_id != impl->claim->owner().session_id)
            for (const auto& prior_resource : prior->resources) if (prior_resource.id == entry.group_participant &&
                prior_resource.prepared != entry.group_prepared) {
                if (error) *error = "predecessor CFO6 group preparation conflicts with its source history";
                return {};
            }
        entry.native = ControlCleanupFileAdjudication::allocate(impl->claim, impl->security, entry.history,
            impl->clock, error, entry.native_participant);
        if (!entry.native) return {};
        impl->entries.push_back(std::move(entry));
    }
    auto result = std::shared_ptr<ControlCleanupFileSourceRecovery>(new ControlCleanupFileSourceRecovery(std::move(impl)));
    result->impl_->set_status(true);
    return result;
}

bool ControlCleanupFileSourceRecovery::reconcile(std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex);
    std::string detail;
    if (!impl_->claim->current(*impl_->security, impl_->clock(), &detail)) {
        impl_->set_status(false); return fail(error, detail.empty() ? "CFO6 source lineage or current authorization changed" : detail);
    }
    for (auto& entry : impl_->entries) {
        const auto native_before = entry.native->status();
        if (!native_before.cleaned) {
            bool done = entry.native->status().resolved || entry.native->inspect(&detail);
            if (done) done = entry.native->dispose(&detail);
            if (done) done = entry.native->cleanup(&detail);
            if (!done) {
                entry.error = detail.empty() ? "CFO6 native source owner remains pending" : detail;
                detail.clear(); continue;
            }
        }
        if (!impl_->settle_group(entry, &detail)) {
            entry.error = detail.empty() ? "CFO6 logical source participant remains pending" : detail;
            detail.clear(); continue;
        }
        entry.error.clear();
    }
    const bool current = impl_->claim->current(*impl_->security, impl_->clock(), &detail);
    impl_->set_status(current);
    if (!impl_->last.complete && error && error->empty())
        *error = impl_->last.error.empty() ? "CFO6 source recovery contains an unknown or pending effect" : impl_->last.error;
    return impl_->last.complete;
}

ControlCleanupFileSourceRecoveryStatus ControlCleanupFileSourceRecovery::status() const {
    std::lock_guard lock(impl_->mutex); return impl_->last;
}

} // namespace chast
