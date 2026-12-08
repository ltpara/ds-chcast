#include "chast/control_cleanup_file_tree_recovery.h"
#include "chast/control_cleanup_directory_borrow.h"
#include "chast/control_cleanup_receive.h"
#include "chast/control_cleanup_receive_history.h"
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
void blob(Bytes& out, const Bytes& value) {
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
bool tag5(const Bytes& value, const char* prefix) {
    return value.size() >= 5 && std::equal(value.begin(), value.begin() + 5, prefix);
}
bool tag3(const Bytes& value, const char* prefix) {
    return value.size() >= 3 && std::equal(value.begin(), value.begin() + 3, prefix);
}
uint32_t u32_at(const Bytes& value, size_t offset) {
    return uint32_t(value[offset]) | (uint32_t(value[offset + 1]) << 8) |
        (uint32_t(value[offset + 2]) << 16) | (uint32_t(value[offset + 3]) << 24);
}
bool read_text(const Bytes& value, size_t& offset, std::string& text_value) {
    if (offset > value.size() || value.size() - offset < 4) return false;
    const auto length = u32_at(value, offset); offset += 4;
    if (length > value.size() - offset) return false;
    text_value.assign(value.begin() + offset, value.begin() + offset + length); offset += length;
    return true;
}
bool read_blob(const Bytes& value, size_t& offset, Bytes& blob_value) {
    if (offset > value.size() || value.size() - offset < 4) return false;
    const auto length = u32_at(value, offset); offset += 4;
    if (length > value.size() - offset) return false;
    blob_value.assign(value.begin() + offset, value.begin() + offset + length); offset += length;
    return true;
}
struct BorrowReader {
    const Bytes& bytes;
    size_t at = 0;
    bool good = true;
    uint64_t number(unsigned width) {
        if (!good || width > bytes.size() - at) { good = false; return 0; }
        uint64_t value = 0;
        for (unsigned i = 0; i != width; ++i) value |= uint64_t(bytes[at++]) << (8 * i);
        return value;
    }
    std::string text16() {
        const auto size = number(2);
        if (!good || size > bytes.size() - at) { good = false; return {}; }
        std::string value(bytes.begin() + at, bytes.begin() + at + static_cast<size_t>(size));
        at += static_cast<size_t>(size);
        return value;
    }
    bool done() const { return good && at == bytes.size(); }
};
bool decode_directory_borrow_preparation(const Bytes& preparation, DirectoryBorrowBinding& binding) {
    if (preparation.size() < 6 || !tag(preparation, "CLP1")) return false;
    size_t offset = 4;
    const auto size = uint64_t(preparation[offset]) | (uint64_t(preparation[offset + 1]) << 8);
    // CLP1 stores the CLN1 length as a little-endian uint16.
    offset += 2;
    if (size != preparation.size() - offset) return false;
    Bytes encoded(preparation.begin() + offset, preparation.end());
    if (!tag(encoded, "CLN1")) return false;
    BorrowReader r{encoded, 4};
    binding.resource = r.number(8); binding.object = r.text16();
    binding.parent_resource = r.number(8); binding.parent_object = r.text16();
    binding.child.resource = r.number(8); binding.child.object = r.text16();
    binding.child.kind = static_cast<DirectoryChildKind>(r.number(1));
    binding.process.pid = static_cast<uint32_t>(r.number(4));
    binding.process.session = static_cast<uint32_t>(r.number(4));
    binding.process.created = r.number(8); binding.process.sid = r.text16();
    binding.root.handle = r.number(8); binding.root.identity.volume = r.number(8);
    for (auto& byte : binding.root.identity.file_id) byte = static_cast<uint8_t>(r.number(1));
    binding.root.identity.created = r.number(8);
    binding.root.identity.attributes = static_cast<uint32_t>(r.number(4));
    binding.root.identity.links = static_cast<uint32_t>(r.number(4));
    const auto path_size = r.number(2);
    if (!r.good || path_size > (encoded.size() - r.at) / 2 || path_size * 2 != encoded.size() - r.at) return false;
    binding.path.clear(); binding.path.reserve(static_cast<size_t>(path_size));
    for (uint64_t i = 0; i != path_size; ++i) binding.path.push_back(static_cast<wchar_t>(r.number(2)));
    Bytes canonical;
    return r.done() && encode_directory_borrow_binding(binding, canonical, nullptr) && canonical == encoded;
}
bool decode_receive_preparation(const Bytes& preparation, FileReceiveBinding& binding) {
    if (preparation.size() < 4 || !tag(preparation, "CRP2")) return false;
    const Bytes encoded(preparation.begin() + 4, preparation.end());
    if (!tag(encoded, "CRB2")) return false;
    BorrowReader r{encoded, 4};
    binding.resource = r.number(8); binding.object = r.text16();
    binding.file_resource = r.number(8); binding.file_object = r.text16();
    binding.offer.transfer_id = static_cast<uint32_t>(r.number(4)); binding.offer.generation = r.text16();
    binding.offer.size = r.number(8);
    for (auto& byte : binding.offer.digest) byte = static_cast<uint8_t>(r.number(1));
    const auto leaf_size = r.number(2);
    if (!r.good || leaf_size > (encoded.size() - r.at) / 2) return false;
    binding.offer.final_leaf.clear(); binding.offer.final_leaf.reserve(static_cast<size_t>(leaf_size));
    for (uint64_t i = 0; i != leaf_size; ++i) binding.offer.final_leaf.push_back(static_cast<wchar_t>(r.number(2)));
    binding.barrier.resource = r.number(8); binding.barrier.object = r.text16();
    if (r.at < encoded.size()) binding.sidecar_required = r.number(1) == 1;
    Bytes canonical;
    return r.done() && encode_file_receive_binding(binding, canonical, nullptr) && canonical == encoded;
}
uint64_t u64_at(const Bytes& value, size_t offset) {
    uint64_t result = 0;
    for (unsigned index = 0; index < 8; ++index) result |= uint64_t(value[offset + index]) << (8 * index);
    return result;
}
bool valid_exit_observation(const Bytes& evidence, const ControlCleanupContext& original) {
    if (evidence.size() != 45 || !tag(evidence, "CPE1") || evidence[4] < 1 || evidence[4] > 3 ||
        u32_at(evidence, 5) != original.process_id || u64_at(evidence, 9) != original.process_created ||
        u32_at(evidence, 17) != original.os_session_id) return false;
    const auto outcome = evidence[4];
    const auto status = u32_at(evidence, 21);
    const auto queried_created = u64_at(evidence, 25);
    const auto queried_exited = u64_at(evidence, 33);
    const auto wait = u32_at(evidence, 41);
    if (outcome == 1) return status == 0 && queried_created == original.process_created && queried_exited && wait == 0;
    if (outcome == 2) return status == 0 && queried_created && queried_created != original.process_created && wait == UINT32_MAX;
    return status == UINT32_C(0xc000000b) && !queried_created && !queried_exited && wait == UINT32_MAX;
}
Bytes exit_observation(const ControlCleanupProducerExit& exit) {
    auto evidence = exit.evidence();
    if (evidence.size() > 45) evidence.resize(45);
    return evidence;
}
bool same_terminal_except_exit_observation(const Bytes& prior, const Bytes& expected,
    const ControlCleanupRecoveryLineage& lineage) {
    if (prior == expected) return true;
    if ((tag5(prior, "CTRE4") && tag5(expected, "CTRE4")) ||
        (tag(prior, "CTE4") && tag(expected, "CTE4")) ||
        ((tag(prior, "CTE5") || tag(prior, "CTE6")) &&
            (tag(expected, "CTE5") || tag(expected, "CTE6")) && prior[3] != expected[3])) return false;
    if (tag5(prior, "CTRE5") && tag5(expected, "CTRE5")) {
        if (prior.size() < 5 + 8 + 4 + 4 + 4 + 8 + 4 + 45 || expected.size() < 5 + 8 + 4 + 4 + 4 + 8 + 4 + 45) return false;
        const size_t text_at = 5 + 8;
        size_t prior_at = text_at, expected_at = text_at;
        std::string prior_session, expected_session;
        if (!read_text(prior, prior_at, prior_session) || !read_text(expected, expected_at, expected_session) ||
            prior_session != expected_session || prior_at + 12 > prior.size() || expected_at + 12 > expected.size() ||
            !std::equal(prior.begin(), prior.begin() + prior_at + 12, expected.begin())) return false;
        prior_at += 12; expected_at += 12;
        Bytes prior_exit, expected_exit;
        if (!read_blob(prior, prior_at, prior_exit) || !read_blob(expected, expected_at, expected_exit)) return false;
        const auto original = std::find_if(lineage.sessions().begin(), lineage.sessions().end(), [&](const auto* session) {
            return session->context.session_id == prior_session;
        });
        return original != lineage.sessions().end() && valid_exit_observation(prior_exit, (*original)->context) &&
            valid_exit_observation(expected_exit, (*original)->context) &&
            std::equal(prior.begin() + prior_at, prior.end(), expected.begin() + expected_at) &&
            prior.size() - prior_at == expected.size() - expected_at;
    }
    if (((tag(prior, "CTE5") && tag(expected, "CTE5")) ||
         (tag(prior, "CTE6") && tag(expected, "CTE6")))) {
        constexpr size_t exits_at = 4 + 8 + 32 + 32;
        if (prior.size() < exits_at + 4 || expected.size() < exits_at + 4 ||
            u32_at(prior, exits_at) == 0 || u32_at(prior, exits_at) > u32_at(expected, exits_at) ||
            !std::equal(prior.begin(), prior.begin() + exits_at, expected.begin())) return false;
        const auto prior_exit_count = u32_at(prior, exits_at);
        size_t prior_at = exits_at + 4, expected_at = exits_at + 4;
        for (size_t index = 0; index < prior_exit_count; ++index) {
            std::string prior_session, expected_session;
            Bytes prior_exit, expected_exit;
            if (!read_text(prior, prior_at, prior_session) || !read_blob(prior, prior_at, prior_exit) ||
                !read_text(expected, expected_at, expected_session) || !read_blob(expected, expected_at, expected_exit) ||
                prior_session != expected_session) return false;
            const auto original = std::find_if(lineage.sessions().begin(), lineage.sessions().end(), [&](const auto* session) {
                return session->context.session_id == prior_session;
            });
            if (original == lineage.sessions().end() || !valid_exit_observation(prior_exit, (*original)->context) ||
                !valid_exit_observation(expected_exit, (*original)->context)) return false;
        }
        for (uint32_t index = prior_exit_count; index < u32_at(expected, exits_at); ++index) {
            std::string expected_session;
            Bytes expected_exit;
            if (!read_text(expected, expected_at, expected_session) || !read_blob(expected, expected_at, expected_exit)) return false;
            const auto original = std::find_if(lineage.sessions().begin(), lineage.sessions().end(), [&](const auto* session) {
                return session->context.session_id == expected_session;
            });
            if (original == lineage.sessions().end() || !valid_exit_observation(expected_exit, (*original)->context)) return false;
        }
        return std::equal(prior.begin() + prior_at, prior.end(), expected.begin() + expected_at) &&
            prior.size() - prior_at == expected.size() - expected_at;
    }
    return false;
}
Bytes source_key(const ControlCleanupResourceHistory& source, uint8_t role) {
    Bytes result{'C','P','R','1'};
    text(result, source.context().session_id); number(result, source.resource_id()); number(result, role);
    number(result, static_cast<uint8_t>(source.resource().kind), 1);
    number(result, source.resource().prepared.size(), 4); result.insert(result.end(), source.resource().prepared.begin(), source.resource().prepared.end());
    number(result, source.records().size(), 4);
    for (const auto& record : source.records()) {
        number(result, record.sequence); number(result, record.effect_sequence);
        number(result, static_cast<uint8_t>(record.kind), 1); hash(result, record.data);
    }
    return result;
}
Bytes participant_preparation(const ControlCleanupResourceHistory& source, uint64_t participant, uint8_t role, const char* magic) {
    Bytes result{static_cast<uint8_t>(magic[0]), static_cast<uint8_t>(magic[1]), static_cast<uint8_t>(magic[2]), static_cast<uint8_t>(magic[3])};
    number(result, participant); text(result, source.context().session_id); number(result, source.resource_id()); number(result, role);
    hash(result, source_key(source, role)); return result;
}
Bytes file_participant_preparation(const ControlCleanupFileHistory& history, uint64_t participant) {
    Bytes result{'C','F','X','2'}; const auto& source = history.original();
    number(result, participant); text(result, source.context().session_id); number(result, source.resource_id());
    number(result, history.directory(), 1); hash(result, source.resource().prepared);
    Bytes source_digest; number(source_digest, source.records().size());
    for (const auto& record : source.records()) {
        number(source_digest, record.sequence); number(source_digest, record.effect_sequence);
        number(source_digest, static_cast<uint8_t>(record.kind), 1); hash(source_digest, record.data);
    }
    hash(result, source_digest); return result;
}
}

struct ControlCleanupFileTreeRecovery::Impl {
    struct Slot {
        enum class Type : uint8_t { File, Directory, Receive, Borrow, Barrier } type = Type::File;
        uint64_t source_resource = 0, participant_resource = 0;
        std::shared_ptr<const ControlCleanupFileHistory> history;
        std::shared_ptr<const ControlCleanupResourceHistory> logical_history;
        std::shared_ptr<const ControlCleanupReceiveHistory> receive;
        std::shared_ptr<ControlCleanupFileAdjudication> native;
        bool prepared = false, terminal = false, resolved = false;
        bool prior_blocked = false;
        std::vector<uint8_t> inherited_terminal;
        std::string error;
    };
    std::shared_ptr<ControlCleanupAdjudicationClaim> claim;
    std::shared_ptr<HostSecurity> security;
    std::function<int64_t()> clock;
    std::vector<Slot> slots;
    mutable std::mutex mutex;
    ControlCleanupFileTreeRecoveryStatus last;

    std::optional<ControlCleanupResource> current_resource(uint64_t id) const {
        for (const auto& session : claim->journal()->sessions())
            if (session.context == claim->owner())
                for (const auto& resource : session.resources) if (resource.id == id) return resource;
        return std::nullopt;
    }
    bool source_resolved(uint64_t id) const {
        return std::any_of(slots.begin(), slots.end(), [&](const auto& slot) {
            return slot.source_resource == id && slot.resolved && slot.terminal;
        });
    }
    bool native_member_matches(const Slot& candidate, const CleanupBarrierMember& member) const {
        if ((candidate.type != Slot::Type::File && candidate.type != Slot::Type::Directory) ||
            candidate.source_resource != member.resource || !candidate.history ||
            candidate.history->preparation().object_id != member.object) return false;
        return (member.kind == CleanupBarrierMemberKind::File && candidate.type == Slot::Type::File) ||
            (member.kind == CleanupBarrierMemberKind::Directory && candidate.type == Slot::Type::Directory);
    }
    bool receive_barrier_ref(const Slot& candidate, CleanupBarrierRef& reference, std::string* error) const {
        if (candidate.receive) {
            reference = candidate.receive->checkpoint().binding.barrier;
            return true;
        }
        const auto history = claim->lineage().source()->resource_history(
            claim->lineage().original().context.session_id, candidate.source_resource, error);
        FileReceiveBinding binding;
        if (!history || !decode_receive_preparation(history->resource().prepared, binding))
            return fail(error, "receiver preparation cannot be attributed to an exact barrier generation");
        reference = binding.barrier;
        return true;
    }
    bool barrier_dependencies(const ControlCleanupBarrierHistory& barrier, std::vector<const Slot*>& result,
        std::string* error) const {
        result.clear();
        std::set<uint64_t> participant_ids;
        for (const auto& member : barrier.members()) {
            if (member.kind != CleanupBarrierMemberKind::File && member.kind != CleanupBarrierMemberKind::Directory)
                return fail(error, "ClipboardStaging barrier has a member kind outside its file tree coordinator");
            const Slot* match = nullptr;
            for (const auto& candidate : slots) if (native_member_matches(candidate, member)) {
                if (match) return fail(error, "lifetime barrier member maps to multiple native participants");
                match = &candidate;
            }
            if (!match) return fail(error, "lifetime barrier member has no exact native file/directory participant");
            if (participant_ids.insert(match->participant_resource).second) result.push_back(match);
        }
        for (const auto& candidate : slots) {
            bool related = false;
            if (candidate.type == Slot::Type::Receive) {
                CleanupBarrierRef reference;
                if (!receive_barrier_ref(candidate, reference, error)) return false;
                related = reference == barrier.reference();
            } else if (candidate.type == Slot::Type::Borrow) {
                if (!candidate.logical_history)
                    return fail(error, "a parent borrow lacks immutable preparation for barrier attribution");
                DirectoryBorrowBinding binding;
                if (!decode_directory_borrow_preparation(candidate.logical_history->resource().prepared, binding))
                    return fail(error, "a parent borrow has malformed canonical preparation for barrier attribution");
                related = std::any_of(barrier.members().begin(), barrier.members().end(), [&](const auto& member) {
                    return member.kind == CleanupBarrierMemberKind::Directory &&
                        member.resource == binding.parent_resource && member.object == binding.parent_object;
                });
            }
            if (related && participant_ids.insert(candidate.participant_resource).second) result.push_back(&candidate);
        }
        std::sort(result.begin(), result.end(), [](const Slot* left, const Slot* right) {
            if (left->source_resource != right->source_resource) return left->source_resource < right->source_resource;
            return left->participant_resource < right->participant_resource;
        });
        return true;
    }
    bool slot_terminal_evidence(const Slot& slot, Bytes& evidence, std::string* error) const {
        if (slot.native) {
            evidence = slot.native->evidence();
            return !evidence.empty();
        }
        const auto saved = current_resource(slot.participant_resource);
        if (!saved || saved->disposition != ControlCleanupDisposition::Verified || saved->retirement_evidence.empty())
            return fail(error, "logical barrier child has no durable verified terminal proof");
        evidence = saved->retirement_evidence;
        return true;
    }
    bool validate_predecessor_logical_terminal(uint64_t participant, const Bytes& preparation,
        const Bytes& proof, const Bytes& legacy, Bytes* inherited_terminal, std::string* error,
        const Bytes* alternate = nullptr) const {
        for (const auto* prior : claim->lineage().sessions()) {
            for (const auto& resource : prior->resources) {
                if (resource.id != participant) continue;
                if (resource.prepared != preparation)
                    return fail(error, "predecessor logical participant preparation conflicts with the sealed source");
                if (resource.disposition == ControlCleanupDisposition::Verified) {
                    if (!same_terminal_except_exit_observation(resource.retirement_evidence, proof, claim->lineage()) &&
                        !same_terminal_except_exit_observation(resource.retirement_evidence, legacy, claim->lineage()) &&
                        (!alternate || !same_terminal_except_exit_observation(resource.retirement_evidence, *alternate, claim->lineage())))
                        return fail(error, "predecessor logical terminal proof conflicts with its exact source and child evidence");
                    if (inherited_terminal) *inherited_terminal = resource.retirement_evidence;
                } else if (resource.disposition != ControlCleanupDisposition::Open || resource.effect_sequence ||
                    resource.effect_pending || resource.effect_not_submitted || !resource.effect_intent.empty() ||
                    !resource.effect_result.empty() || !resource.retirement_evidence.empty()) {
                    return fail(error, "predecessor logical participant has an unresolved or non-reusable terminal outcome");
                }
            }
        }
        return true;
    }
    bool prepare_logical(Slot& slot, std::string* error) {
        if (slot.prepared) return true;
        const auto source = claim->lineage().source()->resource_history(
            claim->lineage().original().context.session_id, slot.source_resource, error);
        if (!source) return false;
        const auto preparation = participant_preparation(*source, slot.participant_resource, 3, "CTR2");
        const auto current = current_resource(slot.participant_resource);
        if (current) {
            if (current->prepared != preparation) return fail(error, "durable receive participant preparation changed");
            slot.prepared = true; return true;
        }
        if (!claim->current(*security, clock(), error)) return false;
        slot.prepared = claim->journal()->prepare_with_cleanup(claim->owner().session_id,
            slot.participant_resource, ControlCleanupResourceKind::ClipboardStaging, preparation, 16, error);
        return slot.prepared;
    }
    bool settle_logical(Slot& slot, std::string* error) {
        if (!slot.receive) { slot.error = "receive journal has no acknowledged checkpoint history"; return false; }
        if (slot.receive->unresolved_effects() || !slot.receive->independently_terminalizable()) {
            slot.error = "receive journal has an unknown effect or no independently terminal logical confirmation";
            return false;
        }
        const auto& checkpoint = slot.receive->checkpoint().binding;
        const auto source = claim->lineage().source()->resource_history(
            claim->lineage().original().context.session_id, slot.source_resource, error);
        if (!source) return false;
        if (!source_resolved(checkpoint.file_resource) || !source_resolved(slot.receive->sidecar_resource())) {
            slot.error = "receive participant waits for independently resolved payload and sidecar";
            return false;
        }
        if (!prepare_logical(slot, error)) return false;
        const auto saved = current_resource(slot.participant_resource);
        if (!saved) return fail(error, "durable receive participant disappeared after preparation");
        std::shared_ptr<const ControlCleanupProducerExit> original_exit;
        for (const auto& exit : claim->producer_observation().exits()) if (exit && exit->original() == slot.receive->context()) {
            if (original_exit) return fail(error, "receive recovery has duplicate original producer exit evidence");
            original_exit = exit;
        }
        if (!original_exit || !original_exit->matches(slot.receive->context()) ||
            (original_exit->outcome() != ControlCleanupProducerExit::Outcome::Exited &&
             original_exit->outcome() != ControlCleanupProducerExit::Outcome::PidReused &&
             original_exit->outcome() != ControlCleanupProducerExit::Outcome::Absent))
            return fail(error, "receive recovery lacks an exact original producer exit observation");
        Bytes proof{'C','T','R','E','5'}; number(proof, slot.source_resource);
        text(proof, slot.receive->context().session_id); number(proof, slot.receive->context().process_id, 4);
        number(proof, slot.receive->context().process_created); blob(proof, exit_observation(*original_exit));
        hash(proof, slot.receive->evidence());
        for (const auto& child : slots) if (child.source_resource == checkpoint.file_resource || child.source_resource == slot.receive->sidecar_resource()) {
            number(proof, child.source_resource); number(proof, child.participant_resource);
            if (child.native) hash(proof, child.native->evidence());
        }
        number(proof, slot.receive->acknowledged_checkpoints()); number(proof, slot.receive->final_digest_observed(), 1);
        const auto preparation = participant_preparation(*source, slot.participant_resource, 3, "CTR2");
        Bytes legacy{'C','T','R','E','3'}; number(legacy, slot.source_resource); hash(legacy, slot.receive->evidence());
        for (const auto& child : slots) if (child.source_resource == checkpoint.file_resource || child.source_resource == slot.receive->sidecar_resource())
            if (child.native) hash(legacy, child.native->evidence());
        number(legacy, slot.receive->acknowledged_checkpoints()); number(legacy, slot.receive->final_digest_observed(), 1);
        Bytes inherited_terminal;
        if (!validate_predecessor_logical_terminal(slot.participant_resource, preparation, proof, legacy,
            &inherited_terminal, error)) return false;
        if (saved->disposition == ControlCleanupDisposition::Verified) {
            if (saved->retirement_evidence != proof && saved->retirement_evidence != legacy)
                return fail(error, "verified receive participant terminal proof does not match its exact source, exit and native history");
            slot.terminal = true; slot.resolved = true; return true;
        }
        if (saved->disposition == ControlCleanupDisposition::Open &&
            !claim->journal()->retire(claim->owner().session_id, slot.participant_resource, error)) return false;
        const auto terminal = inherited_terminal.empty() ? proof : inherited_terminal;
        if (!claim->journal()->verify(claim->owner().session_id, slot.participant_resource, terminal, error)) {
            const auto after = current_resource(slot.participant_resource);
            if (!after || after->disposition != ControlCleanupDisposition::Verified || after->retirement_evidence != terminal) return false;
        }
        slot.terminal = true; slot.resolved = true; return true;
    }
    bool settle_native(Slot& slot, std::string* error) {
        if (!slot.native) return fail(error, "native participant was not allocated");
        auto state = slot.native->status();
        if (!state.resolved) {
            if (!slot.native->dispose(error)) {
                state = slot.native->status();
                slot.error = error ? *error : "native participant disposition is pending";
                // Keep the actual owner alive. This covers a child ordering
                // wait, replacement, external sharing and every ambiguous
                // native outcome; cleanup must not turn an unresolved
                // namespace into a terminal participant.
                return false;
            }
        }
        if (!slot.native->cleanup(error)) {
            slot.error = error ? *error : "native participant cleanup is pending";
            return false;
        }
        state = slot.native->status();
        slot.terminal = state.cleaned;
        slot.resolved = state.resolved;
        if (!slot.terminal || (!slot.resolved && slot.type == Slot::Type::Directory)) {
            slot.error = "native participant reached cleanup without a resolved namespace";
            return false;
        }
        return true;
    }
    bool settle_aux(Slot& slot, std::string* error) {
        if (!slot.logical_history) return fail(error, "parent borrow/barrier has no immutable source history");
        if (slot.type == Slot::Type::Barrier) {
            const auto source = claim->lineage().source();
            std::string history_error;
            const auto barrier = ControlCleanupBarrierHistory::read(source, claim->lineage().original().context.session_id,
                slot.source_resource, &history_error);
            if (!barrier || !barrier->registrations_complete()) {
                slot.error = history_error.empty() ? "lifetime barrier registrations are incomplete" : history_error;
                return false;
            }
            std::vector<const Slot*> children;
            if (!barrier_dependencies(*barrier, children, error)) {
                slot.error = error && !error->empty() ? *error : "lifetime barrier members cannot be attributed to this generation";
                return false;
            }
            const auto& exits = claim->producer_observation().exits();
            bool exits_valid = exits.size() == claim->lineage().sessions().size();
            for (size_t index = 0; exits_valid && index < exits.size(); ++index) {
                const auto& exit = exits[index];
                const auto& original = claim->lineage().sessions()[index]->context;
                exits_valid = exit && exit->original() == original && exit->matches(original) &&
                    (exit->outcome() == ControlCleanupProducerExit::Outcome::Exited ||
                     exit->outcome() == ControlCleanupProducerExit::Outcome::PidReused ||
                     exit->outcome() == ControlCleanupProducerExit::Outcome::Absent);
            }
            if (!exits_valid) {
                slot.error = "lifetime barrier recovery lacks an independent exact producer exit proof";
                return false;
            }
            const bool children_done = std::all_of(children.begin(), children.end(), [](const auto* child) {
                return child->terminal && child->resolved;
            });
            if (!children_done) {
                slot.error = "lifetime barrier waits for its registered members and related receiver/borrow participants";
                return false;
            }
            const auto preparation = participant_preparation(*slot.logical_history, slot.participant_resource, 4, "CBT2");
            auto saved = current_resource(slot.participant_resource);
            if (saved && saved->prepared != preparation) return fail(error, "barrier participant preparation changed");
            if (!saved) {
                if (!claim->current(*security, clock(), error) || !claim->journal()->prepare_with_cleanup(
                    claim->owner().session_id, slot.participant_resource, ControlCleanupResourceKind::ClipboardStaging,
                    preparation, 16, error)) return false;
                saved = current_resource(slot.participant_resource);
            }
            if (!saved) return fail(error, "barrier participant preparation disappeared");
            Bytes legacy{'C','T','E','3'}; number(legacy, slot.source_resource); hash(legacy, barrier->evidence()); hash(legacy, barrier->terminal());
            for (const auto& exit : exits) hash(legacy, exit->evidence());
            for (const auto& child : slots) if (&child != &slot && child.terminal) {
                if (child.native) hash(legacy, child.native->evidence());
                else if (child.receive) hash(legacy, child.receive->evidence());
                else if (child.logical_history) hash(legacy, child.logical_history->resource().retirement_evidence);
            }
            Bytes legacy_v5{'C','T','E','5'}; number(legacy_v5, slot.source_resource);
            hash(legacy_v5, barrier->evidence()); hash(legacy_v5, barrier->terminal());
            number(legacy_v5, exits.size(), 4);
            for (const auto& exit : exits) {
                text(legacy_v5, exit->original().session_id); blob(legacy_v5, exit_observation(*exit));
            }
            for (const auto& child : slots) if (&child != &slot && child.terminal && child.resolved &&
                (child.type == Slot::Type::File || child.type == Slot::Type::Directory ||
                 child.type == Slot::Type::Receive || child.type == Slot::Type::Borrow)) {
                number(legacy_v5, child.source_resource); number(legacy_v5, child.participant_resource);
                if (child.native) hash(legacy_v5, child.native->evidence());
                else {
                    const auto child_saved = current_resource(child.participant_resource);
                    if (!child_saved || child_saved->disposition != ControlCleanupDisposition::Verified || child_saved->retirement_evidence.empty())
                        return fail(error, "lifetime barrier child participant lacks its exact durable terminal proof");
                    hash(legacy_v5, child_saved->retirement_evidence);
                }
            }
            Bytes proof{'C','T','E','6'}; number(proof, slot.source_resource);
            hash(proof, barrier->evidence()); hash(proof, barrier->terminal()); number(proof, exits.size(), 4);
            for (const auto& exit : exits) {
                text(proof, exit->original().session_id); blob(proof, exit_observation(*exit));
            }
            number(proof, children.size(), 4);
            for (const auto* child : children) {
                Bytes child_evidence;
                if (!child->terminal || !child->resolved || !slot_terminal_evidence(*child, child_evidence, error))
                    return fail(error, "lifetime barrier member lacks its exact resolved participant proof");
                number(proof, static_cast<uint8_t>(child->type), 1);
                number(proof, child->source_resource); number(proof, child->participant_resource);
                hash(proof, child_evidence);
            }
            Bytes inherited_terminal;
            if (!validate_predecessor_logical_terminal(slot.participant_resource, preparation, proof, legacy,
                &inherited_terminal, error, &legacy_v5)) return false;
            if (saved->disposition == ControlCleanupDisposition::Verified) {
                if (saved->retirement_evidence != proof && saved->retirement_evidence != legacy &&
                    saved->retirement_evidence != legacy_v5)
                    return fail(error, "verified lifetime barrier participant proof conflicts with its exact exits and children");
                slot.terminal = true; slot.resolved = true; return true;
            }
            if (saved->disposition == ControlCleanupDisposition::Open &&
                !claim->journal()->retire(claim->owner().session_id, slot.participant_resource, error)) return false;
            const auto terminal = inherited_terminal.empty() ? proof : inherited_terminal;
            if (!claim->journal()->verify(claim->owner().session_id, slot.participant_resource, terminal, error)) {
                const auto done = current_resource(slot.participant_resource);
                if (!done || done->disposition != ControlCleanupDisposition::Verified || done->retirement_evidence != terminal) return false;
            }
            slot.terminal = true; slot.resolved = true; return true;
        }
        DirectoryBorrowBinding borrow_binding;
        const Slot* borrowed_child = nullptr;
        if (slot.type == Slot::Type::Borrow) {
            if (!decode_directory_borrow_preparation(slot.logical_history->resource().prepared, borrow_binding))
                return fail(error, "parent borrow has malformed canonical source preparation");
            for (const auto& candidate : slots) {
                const bool same_type = borrow_binding.child.kind == DirectoryChildKind::Directory ?
                    candidate.type == Slot::Type::Directory : candidate.type == Slot::Type::File;
                if (!same_type || candidate.source_resource != borrow_binding.child.resource || !candidate.history ||
                    candidate.history->preparation().object_id != borrow_binding.child.object) continue;
                if (borrowed_child) return fail(error, "parent borrow child maps to multiple recovery participants");
                borrowed_child = &candidate;
            }
            if (borrowed_child) {
                if (!borrowed_child->terminal || !borrowed_child->resolved) {
                    slot.error = "parent borrow waits for its exact native child participant";
                    return false;
                }
            } else {
                const bool child_was_never_prepared = std::none_of(claim->lineage().original().resources.begin(),
                    claim->lineage().original().resources.end(), [&](const auto& resource) {
                        return resource.id == borrow_binding.child.resource;
                    });
                if (!child_was_never_prepared) {
                    slot.error = "parent borrow child exists in source history but has no exact native participant";
                    return false;
                }
            }
        }
        const auto role = slot.type == Slot::Type::Borrow ? uint8_t{5} : uint8_t{4};
        const auto preparation = participant_preparation(*slot.logical_history, slot.participant_resource,
            role, slot.type == Slot::Type::Borrow ? "CBR2" : "CBT2");
        auto saved = current_resource(slot.participant_resource);
        if (saved && saved->prepared != preparation) return fail(error, "logical participant preparation changed");
        if (!saved) {
            if (!claim->current(*security, clock(), error) || !claim->journal()->prepare_with_cleanup(
                claim->owner().session_id, slot.participant_resource, ControlCleanupResourceKind::ClipboardStaging,
                preparation, 16, error)) return false;
            saved = current_resource(slot.participant_resource);
        }
        if (!saved) return fail(error, "logical participant preparation disappeared");
        Bytes legacy{static_cast<uint8_t>('C'), static_cast<uint8_t>(slot.type == Slot::Type::Borrow ? 'B' : 'T'), 'E', '2'};
        number(legacy, slot.source_resource); hash(legacy, slot.logical_history->resource().prepared);
        for (const auto& child : slots) if (&child != &slot && child.native) hash(legacy, child.native->evidence());
        Bytes legacy_v3 = legacy; legacy_v3[3] = '3';
        hash(legacy_v3, source_key(*slot.logical_history, 5));
        for (const auto& child : slots) if (&child != &slot && child.native) hash(legacy_v3, child.native->evidence());
        Bytes proof{'C','B','E','4'}; number(proof, slot.source_resource);
        hash(proof, source_key(*slot.logical_history, 5)); number(proof, borrowed_child ? 1 : 0, 1);
        if (borrowed_child) {
            Bytes child_evidence;
            if (!slot_terminal_evidence(*borrowed_child, child_evidence, error)) return false;
            number(proof, static_cast<uint8_t>(borrow_binding.child.kind), 1);
            number(proof, borrowed_child->source_resource); number(proof, borrowed_child->participant_resource);
            hash(proof, child_evidence);
        } else {
            // The sealed source shows that this lease never published a child
            // preparation; it does not resolve any failed or unknown effect.
            number(proof, static_cast<uint8_t>(borrow_binding.child.kind), 1);
            number(proof, borrow_binding.child.resource); text(proof, borrow_binding.child.object);
        }
        if (!validate_predecessor_logical_terminal(slot.participant_resource, preparation, proof, legacy,
            nullptr, error, &legacy_v3)) return false;
        if (saved->disposition == ControlCleanupDisposition::Verified) {
            if (saved->retirement_evidence != proof && saved->retirement_evidence != legacy &&
                saved->retirement_evidence != legacy_v3)
                return fail(error, "verified parent-borrow proof conflicts with its exact source and child participant");
            slot.terminal = true; slot.resolved = true; return true;
        }
        if (saved->disposition == ControlCleanupDisposition::Open &&
            !claim->journal()->retire(claim->owner().session_id, slot.participant_resource, error)) return false;
        if (!claim->journal()->verify(claim->owner().session_id, slot.participant_resource, proof, error)) {
            const auto done = current_resource(slot.participant_resource);
            if (!done || done->disposition != ControlCleanupDisposition::Verified || done->retirement_evidence != proof) return false;
        }
        slot.terminal = true; slot.resolved = true; return true;
    }
    void set_status(bool source_current) {
        ControlCleanupFileTreeRecoveryStatus result;
        result.source_current = source_current;
        result.participants = slots.size();
        for (const auto& slot : slots) {
            if (slot.type == Slot::Type::File || slot.type == Slot::Type::Directory) ++result.native_participants;
            else {
                ++result.logical_participants;
                if (slot.type == Slot::Type::Borrow) ++result.borrow_participants;
                if (slot.type == Slot::Type::Barrier) ++result.barrier_participants;
            }
            if (slot.native) {
                const auto state = slot.native->status();
                result.inspected += state.inspected;
                result.resolved += state.resolved;
                result.cleaned += state.cleaned;
            } else if (slot.terminal) {
                ++result.resolved; ++result.cleaned;
            }
            if (!slot.terminal || !slot.resolved) {
                ++result.pending; result.pending_resources.push_back(slot.source_resource);
                if (!slot.error.empty()) ++result.blocked;
            }
            if (result.error.empty() && !slot.error.empty()) result.error = slot.error;
        }
        result.complete = result.source_current && result.pending == 0;
        last = std::move(result);
    }
};

ControlCleanupFileTreeRecovery::ControlCleanupFileTreeRecovery(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ControlCleanupFileTreeRecovery::~ControlCleanupFileTreeRecovery() = default;

std::shared_ptr<ControlCleanupFileTreeRecovery> ControlCleanupFileTreeRecovery::allocate(
    std::shared_ptr<ControlCleanupAdjudicationClaim> claim, std::shared_ptr<HostSecurity> security,
    std::function<int64_t()> clock, std::string* error) {
    if (error) error->clear();
    if (!claim || !security || !clock || !claim->current(*security, clock(), error)) {
        if (error && error->empty()) *error = "file tree recovery needs a current adjudication claim";
        return {};
    }
    auto impl = std::make_unique<Impl>(); impl->claim = std::move(claim); impl->security = std::move(security); impl->clock = std::move(clock);
    const auto lineage = impl->claim->lineage_handle();
    const auto& source = lineage->original();
    std::set<uint64_t> ids;
    for (const auto& resource : source.resources) {
        // The source session may legitimately use resource 64 for its
        // lifetime barrier. The adjudication claim's resource 64 lives in
        // the successor session and is therefore not present in this list;
        // do not drop the original barrier by numeric ID.
        if (resource.kind != ControlCleanupResourceKind::ClipboardStaging) continue;
        Impl::Slot slot; slot.source_resource = resource.id;
        if (tag3(resource.prepared, "CDA")) {
            slot.type = resource.prepared.size() >= 4 && resource.prepared[3] >= '1' && resource.prepared[3] <= '4' ?
                Impl::Slot::Type::Directory : Impl::Slot::Type::Barrier;
            if (slot.type == Impl::Slot::Type::Directory)
                slot.history = ControlCleanupFileHistory::read_directory(lineage, source.context.session_id, resource.id, error);
        } else if (tag(resource.prepared, "CFO4") || tag(resource.prepared, "CFO5")) {
            slot.type = Impl::Slot::Type::File;
            slot.history = ControlCleanupFileHistory::read(lineage, source.context.session_id, resource.id, error);
        } else if (tag3(resource.prepared, "CRP")) {
            slot.type = Impl::Slot::Type::Receive;
            slot.receive = ControlCleanupReceiveHistory::read(impl->claim->journal(), source.context.session_id, resource.id, 0, error);
            if (!slot.receive && error) { slot.error = *error; error->clear(); }
        } else if (tag3(resource.prepared, "CLP")) {
            slot.type = Impl::Slot::Type::Borrow;
            slot.logical_history = lineage->source()->resource_history(source.context.session_id, resource.id, error);
        } else if (tag(resource.prepared, "CBP1")) {
            slot.type = Impl::Slot::Type::Barrier;
            slot.logical_history = lineage->source()->resource_history(source.context.session_id, resource.id, error);
        } else continue;
        if (slot.type == Impl::Slot::Type::File || slot.type == Impl::Slot::Type::Directory) {
            if (!slot.history) return {};
            slot.participant_resource = ControlCleanupAdjudicationClaim::participant_resource_id(
                source.context.session_id, resource.id, slot.type == Impl::Slot::Type::Directory ? 2 : 1);
        } else {
            const auto role = slot.type == Impl::Slot::Type::Receive ? uint8_t{3} :
                slot.type == Impl::Slot::Type::Borrow ? uint8_t{5} : uint8_t{4};
            slot.participant_resource = ControlCleanupAdjudicationClaim::participant_resource_id(source.context.session_id, resource.id, role);
        }
        if (!ids.insert(slot.participant_resource).second || slot.participant_resource == ControlCleanupAdjudicationClaim::resource_id) {
            if (error) *error = "ClipboardStaging participant resource identifiers collide";
            return {};
        }
        impl->slots.push_back(std::move(slot));
    }
    std::stable_sort(impl->slots.begin(), impl->slots.end(), [](const auto& a, const auto& b) {
        const auto rank = [](const auto& slot) {
            if (slot.type == Impl::Slot::Type::File) return 1;
            if (slot.type == Impl::Slot::Type::Receive) return 2;
            if (slot.type == Impl::Slot::Type::Directory) return 3;
            if (slot.type == Impl::Slot::Type::Borrow) return 4;
            return 5;
        };
        if (rank(a) != rank(b)) return rank(a) < rank(b);
        if (a.history && b.history && a.type == Impl::Slot::Type::Directory && b.type == Impl::Slot::Type::Directory)
            return a.history->parent_chain().size() > b.history->parent_chain().size();
        return a.source_resource < b.source_resource;
    });
    auto result = std::shared_ptr<ControlCleanupFileTreeRecovery>(new ControlCleanupFileTreeRecovery(std::move(impl)));
    for (auto& slot : result->impl_->slots) if (slot.history) {
        const auto expected = file_participant_preparation(*slot.history, slot.participant_resource);
        for (const auto* prior : lineage->sessions()) {
            if (prior->context.session_id == result->impl_->claim->owner().session_id) continue;
            for (const auto& resource : prior->resources) {
                if (resource.id != slot.participant_resource || resource.prepared != expected) continue;
                if (resource.disposition == ControlCleanupDisposition::Verified && !resource.retirement_evidence.empty())
                    slot.inherited_terminal = resource.retirement_evidence;
                else if (resource.disposition != ControlCleanupDisposition::Open || resource.effect_sequence || resource.effect_pending)
                    slot.prior_blocked = true;
            }
        }
        if (slot.prior_blocked) {
            slot.error = "a predecessor file participant has no durable terminal proof; preserve its native effect";
            continue;
        }
        slot.native = ControlCleanupFileAdjudication::allocate(result->impl_->claim, result->impl_->security,
            slot.history, result->impl_->clock, error, slot.participant_resource, std::move(slot.inherited_terminal));
        if (!slot.native) return {};
    }
    result->impl_->set_status(true);
    return result;
}

bool ControlCleanupFileTreeRecovery::reconcile(std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex);
    std::string detail;
    if (!impl_->claim->current(*impl_->security, impl_->clock(), &detail)) {
        impl_->set_status(false); return fail(error, detail.empty() ? "adjudication claim is no longer current" : detail);
    }
    for (auto& slot : impl_->slots) {
        if (slot.terminal && slot.resolved) {
            const uint8_t role = slot.type == Impl::Slot::Type::File ? 1 :
                slot.type == Impl::Slot::Type::Directory ? 2 :
                slot.type == Impl::Slot::Type::Receive ? 3 :
                slot.type == Impl::Slot::Type::Barrier ? 4 : 5;
            const auto& source = impl_->claim->lineage().original().context.session_id;
            if (!impl_->claim->record_resolved_resource(source, slot.source_resource, slot.participant_resource,
                source, slot.source_resource, role, &detail)) {
                slot.error = detail; detail.clear();
            }
            continue;
        }
        bool done = false;
        if (slot.prior_blocked) { detail = slot.error; }
        else if (slot.type == Impl::Slot::Type::File || slot.type == Impl::Slot::Type::Directory) done = impl_->settle_native(slot, &detail);
        else if (slot.type == Impl::Slot::Type::Receive) done = impl_->settle_logical(slot, &detail);
        else done = impl_->settle_aux(slot, &detail);
        if (done) {
            const uint8_t role = slot.type == Impl::Slot::Type::File ? 1 :
                slot.type == Impl::Slot::Type::Directory ? 2 :
                slot.type == Impl::Slot::Type::Receive ? 3 :
                slot.type == Impl::Slot::Type::Barrier ? 4 : 5;
            const auto& source = impl_->claim->lineage().original().context.session_id;
            done = impl_->claim->record_resolved_resource(source, slot.source_resource, slot.participant_resource,
                source, slot.source_resource, role, &detail);
        }
        if (!done && slot.error.empty()) slot.error = detail;
        detail.clear();
    }
    const auto current = impl_->claim->current(*impl_->security, impl_->clock(), &detail);
    impl_->set_status(current);
    if (impl_->last.complete && !impl_->claim->record_exit_only_resources(&detail)) {
        impl_->last.complete = false; impl_->last.error = detail.empty() ? "transport exit participants remain pending" : detail;
    }
    if (!impl_->last.complete && error && error->empty()) *error = impl_->last.error.empty() ? "ClipboardStaging participants remain pending" : impl_->last.error;
    return impl_->last.complete;
}

ControlCleanupFileTreeRecoveryStatus ControlCleanupFileTreeRecovery::status() const {
    std::lock_guard lock(impl_->mutex); return impl_->last;
}
}
