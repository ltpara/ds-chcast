#define NOMINMAX
#include "chast/control_cleanup_receive_history.h"
#include "control_cleanup_receive_fixture.h"
#include <map>
#include <type_traits>

namespace {
using namespace chast;
using namespace chast_test_receive;
using Bytes = std::vector<uint8_t>;
using Op = ControlCleanupRecordKind;
int failures = 0;
void check(bool value, const char* message) { std::printf("%s %s\n", value ? "PASS" : "FAIL", message); if (!value) ++failures; }
bool tag(const Bytes& b, const char* value) { return b.size() >= 4 && std::equal(b.begin(), b.begin() + 4, value); }
void rehash_result(Bytes& result, const Bytes& intent) { SHA256(intent.data(), intent.size(), result.data() + result.size() - 32); }
static_assert(!std::is_default_constructible_v<ControlCleanupReceiveHistory>);
static_assert(!std::is_copy_constructible_v<ControlCleanupReceiveHistory>);
struct Copy {
    std::filesystem::path base, store;
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    explicit Copy(ControlCleanupContext c) : context(std::move(c)) {
        base = chast_test::scratch_directory("checkpoint-history-copy-" + generate_control_cleanup_id()); if (base.empty()) return;
        store = base / "journal"; std::string error;
        if (harden_machine_state_directory(store.wstring(), &error)) journal = ControlCleanupJournal::open(store.wstring(), context.store, &error);
    }
    ~Copy() { journal.reset(); if (!base.empty()) { std::error_code error; std::filesystem::remove_all(base, error); } }
    bool append(const ControlCleanupRecord& r) {
        std::string error; const auto& id = context.session_id;
        switch (r.kind) {
        case Op::Begin: return journal->begin(context, &error);
        case Op::Prepare: return journal->prepare(id, r.resource, r.resource_kind, r.data, &error);
        case Op::PrepareCleanup: return journal->prepare_with_cleanup(id, r.resource, r.resource_kind, r.data, r.cleanup_records, &error);
        case Op::ReserveCleanup: return journal->reserve_cleanup(id, r.resource, r.cleanup_records, &error);
        case Op::Intent: return journal->effect_intent(id, r.resource, r.effect_sequence, r.data, &error);
        case Op::CleanupIntent: return journal->cleanup_intent(id, r.resource, r.effect_sequence, r.data, &error);
        case Op::Result: return journal->effect_result(id, r.resource, r.effect_sequence, r.data, &error);
        case Op::NotSubmitted: return journal->effect_not_submitted(id, r.resource, r.effect_sequence, r.data, &error);
        case Op::Retire: return journal->retire(id, r.resource, &error);
        case Op::Verify: return journal->verify(id, r.resource, r.data, &error);
        case Op::Abandon: return journal->abandon(id, r.resource, r.data, &error);
        case Op::End: return journal->end(id, &error);
        }
        return false;
    }
    bool populate(const std::vector<ControlCleanupRecord>& records) { if (!journal) return false; for (const auto& r : records) if (!append(r)) return false; return true; }
};
std::vector<ControlCleanupRecord> records(Fixture& f, uint64_t receiver, uint64_t payload, uint64_t sidecar) {
    std::map<uint64_t, ControlCleanupRecord> out; std::string error;
    const auto sessions = f.journal->sessions();
    for (const auto& resource : sessions[0].resources) {
        if (resource.id != receiver && resource.id != payload && resource.id != sidecar && resource.id < 64) continue;
        const auto h = f.journal->resource_history(f.context.session_id, resource.id, &error); if (!h) return {};
        for (const auto& record : h->records()) out.emplace(record.sequence, record);
    }
    std::vector<ControlCleanupRecord> result; for (auto& [sequence, record] : out) result.push_back(std::move(record)); return result;
}
void actual_history_and_tampering() {
    Fixture f; const std::string payload = "exact checkpoint history original body";
    auto r = f.receive(payload, 31, {}, {}, {}, true, true);
    if (!r->receiver) { check(false, "checkpoint history fixture opens actual body and sidecar"); return; }
    std::string error, final; FileReceiveCheckpoint empty, first, later; Bytes original;
    check(r->receiver->checkpoint(empty, &error) && r->receiver->write(reinterpret_cast<const uint8_t*>(payload.data()), 9, &error) &&
        r->receiver->checkpoint(first, &error) && r->journal->checkpoint_evidence(first, original) &&
        r->receiver->write(reinterpret_cast<const uint8_t*>(payload.data() + 9), payload.size() - 9, &error) && r->receiver->checkpoint(later, &error),
        "actual empty and successive original prefixes Flush and acknowledge");
    const auto receiver = r->observer.binding.resource, body = r->observer.binding.file_resource;
    const auto before = f.journal->head(); const auto writes = r->writes.load(), flushes = r->flushes.load(), metadata_writes = r->metadata_writes.load();
    auto h = ControlCleanupReceiveHistory::read(f.journal, f.context.session_id, receiver, first.ordinal, &error);
    if (!h) { std::printf("history: %s\n", error.c_str()); check(false, "original checkpoint reconstructs"); return; }
    check(h->checkpoint() == first && h->evidence() == original && h->context() == f.context && h->current(*f.journal) &&
        h->acknowledged_checkpoints() == 3 && !h->unresolved_effects() && !h->final_digest_observed() &&
        h->payload_parent() == r->preparation.parent && h->payload_leaf() == r->preparation.leaf && h->payload_identity() == r->backend->status().identity &&
        h->payload_parent_identity() == r->preparation.borrowed_parent->root.identity && h->sidecar_identity().created,
        "sealed reconstruction matches exact original CCP1, all prefix links, file identity and recorded parent without adopting handles");
    const auto sidecar = h->sidecar_resource();
    auto latest = ControlCleanupReceiveHistory::read(f.journal, f.context.session_id, receiver, 0, &error);
    auto zero = ControlCleanupReceiveHistory::read(f.journal, f.context.session_id, receiver, 1, &error);
    check(latest && latest->checkpoint() == later && zero && zero->checkpoint() == empty &&
        !ControlCleanupReceiveHistory::read(f.journal, f.context.session_id, receiver, 4, &error) &&
        !ControlCleanupReceiveHistory::read(f.journal, f.context.session_id, body, 0, &error) &&
        !ControlCleanupReceiveHistory::read(f.journal, f.context.session_id, receiver, kMaxReceiveCheckpoints + 1, &error) &&
        f.journal->head() == before && r->writes == writes && r->flushes == flushes && r->metadata_writes == metadata_writes,
        "latest, earlier and empty prefixes read without any native effect or journal mutation; missing/wrong identities refuse");
    const auto saved = records(f, receiver, body, sidecar);
    Copy baseline(f.context); check(!saved.empty() && baseline.populate(saved), "isolated copied original records retain a valid full journal chain");
    auto copied = baseline.journal ? ControlCleanupReceiveHistory::read(baseline.journal, f.context.session_id, receiver, first.ordinal, &error) : nullptr;
    check(copied && copied->evidence() == original && !h->current(*baseline.journal), "a reopened byte-equivalent history reconstructs independently and cannot adopt another writer's seal");
    FileObjectIntent no_submit; no_submit.object_id = r->preparation.object_id; no_submit.sequence = later.flush_sequence + 1;
    // A canonical unsubmitted attempt needs only the recorded handle bits,
    // which are evidence here and are never used as a live Windows handle.
    for (const auto& record : saved) if (record.resource == body && record.effect_sequence == later.flush_sequence && tag(record.data, "CFI1")) {
        no_submit.handle = 0; for (unsigned n = 0; n < 8; ++n) no_submit.handle |= uint64_t(record.data[47 + n]) << (8 * n);
    }
    no_submit.api = FileObjectApi::Read; no_submit.offset = payload.size(); no_submit.requested = 1;
    Bytes unsubmitted; const bool no_submit_saved = encode_control_cleanup_file_intent(no_submit, unsubmitted, &error) &&
        baseline.journal->retire(f.context.session_id, body, &error) && baseline.journal->effect_not_submitted(f.context.session_id, body, no_submit.sequence, unsubmitted, &error);
    auto unsubmitted_history = no_submit_saved ? ControlCleanupReceiveHistory::read(baseline.journal, f.context.session_id, receiver, first.ordinal, &error) : nullptr;
    check(unsubmitted_history && unsubmitted_history->checkpoint() == first && !unsubmitted_history->unresolved_effects(),
        "standalone original NotSubmitted evidence after a failed Intent publication cannot erase an earlier acknowledged prefix or fabricate a native return");
    // Each mutation is republished by this test's own journal, so it has a
    // valid outer CCJ1 checksum/sequence. The inner bindings must still fail.
    for (unsigned field = 0; field < 12; ++field) {
        auto changed = saved; bool mutated = false;
        for (auto& record : changed) {
            if (mutated) break;
            if (field == 0 && record.resource == receiver && tag(record.data, "CRP2")) { record.data.back() = 2; mutated = true; }
            if (field == 1 && record.resource == body && tag(record.data, "CFO4")) { record.data.pop_back(); mutated = true; }
            if (field == 2 && record.resource == sidecar && tag(record.data, "CFO5")) { record.data.back() ^= 1; mutated = true; }
            if ((field == 3 || field == 4 || field == 5) && record.resource == receiver && tag(record.data, "CCI1")) {
                const size_t binding_length = record.data[10] | (size_t(record.data[11]) << 8);
                if (field == 3) record.data[12 + binding_length + 8] ^= 1; // original offset
                if (field == 4) record.data.back() ^= 1; // previous checkpoint result hash
                if (field == 5) record.data[record.data.size() - 33] ^= 1; // native Flush result proof
                for (auto& result : changed) if (result.resource == receiver && result.effect_sequence == record.effect_sequence && tag(result.data, "CCR1")) rehash_result(result.data, record.data);
                mutated = true;
            }
            if (field == 6 && record.resource == sidecar && tag(record.data, "CFI1") && record.data[46] == static_cast<uint8_t>(FileObjectApi::Write)) { record.data.back() ^= 1; mutated = true; }
            if (field == 7 && record.resource == body && tag(record.data, "CFR1") && record.data[12] == static_cast<uint8_t>(FileObjectApi::QueryIdentity)) { record.data[13] = 1; mutated = true; }
            if (field == 8 && record.resource == body && tag(record.data, "CFI1") && record.data[46] == static_cast<uint8_t>(FileObjectApi::Flush)) { record.data[47] ^= 1; mutated = true; }
            if (field == 9 && tag(record.data, "CLP1")) { record.data.back() ^= 1; mutated = true; }
            if (field == 10 && tag(record.data, "CDR1") && record.data[12] == static_cast<uint8_t>(DirectoryApi::QueryIdentity)) { record.data.back() ^= 1; mutated = true; }
            if (field == 11 && tag(record.data, "CBR1")) { record.data.back() = 2; mutated = true; }
        }
        Copy copy(f.context); const bool valid_outer_chain = mutated && copy.populate(changed);
        auto rejected = valid_outer_chain ? ControlCleanupReceiveHistory::read(copy.journal, f.context.session_id, receiver, 0, &error) : nullptr;
        check(valid_outer_chain && !rejected && !error.empty() && !copy.journal->requires_reopen(),
            "reconstruction rejects a substituted canonical binding, preparation, prefix, chain, metadata Write or native result under a valid outer journal");
    }
    auto pending_records = saved;
    // Preserve a genuine later native Flush intent while omitting only its
    // result and the corresponding logical checkpoint. Earlier proof remains.
    uint64_t pending_at = 0;
    for (const auto& record : saved) if (record.resource == body && record.effect_sequence == later.flush_sequence && record.kind == Op::Intent) pending_at = record.sequence;
    pending_records.erase(std::remove_if(pending_records.begin(), pending_records.end(), [&](const auto& record) { return record.sequence > pending_at; }), pending_records.end());
    Copy uncertain(f.context); const bool valid_pending = pending_at && uncertain.populate(pending_records);
    auto prior = valid_pending ? ControlCleanupReceiveHistory::read(uncertain.journal, f.context.session_id, receiver, 0, &error) : nullptr;
    check(prior && prior->checkpoint() == first && prior->unresolved_effects() && prior->acknowledged_checkpoints() == 2 &&
        uncertain.journal->sessions()[0].outstanding(), "unknown later native intent remains unresolved while the earlier acknowledged prefix is preserved as evidence");
    Copy intervening(f.context); bool inserted = false, populated = intervening.journal != nullptr;
    for (const auto& record : saved) {
        if (record.resource == receiver && record.effect_sequence > first.ordinal + 1) break;
        if (record.resource == receiver && record.effect_sequence == first.ordinal + 1 && record.kind == Op::Intent) {
            FileObjectIntent query; query.object_id = r->preparation.object_id; query.sequence = first.flush_sequence + 1; query.api = FileObjectApi::QueryIdentity;
            for (const auto& native : saved) if (native.resource == body && native.effect_sequence == first.flush_sequence && tag(native.data, "CFI1")) {
                for (unsigned n = 0; n < 8; ++n) query.handle |= uint64_t(native.data[47 + n]) << (8 * n);
            }
            FileObjectResult returned; returned.sequence = query.sequence; returned.api = query.api; returned.executed = 7; returned.handle = query.handle;
            returned.values = {1, 1, 1, 0, 0}; returned.identity = h->payload_identity(); returned.length = first.offset;
            Bytes request, response;
            populated &= encode_control_cleanup_file_intent(query, request, &error) && encode_control_cleanup_file_result(returned, response, &error) &&
                intervening.journal->effect_intent(f.context.session_id, body, query.sequence, request, &error) && intervening.journal->effect_result(f.context.session_id, body, query.sequence, response, &error);
            inserted = true;
        }
        if (inserted && record.resource == body && record.effect_sequence > first.flush_sequence) continue;
        populated &= intervening.append(record);
    }
    auto invalid_latest = populated && inserted ? ControlCleanupReceiveHistory::read(intervening.journal, f.context.session_id, receiver, first.ordinal, &error) : nullptr;
    check(populated && inserted && !invalid_latest && !error.empty(), "a different native effect between Flush and logical confirmation cannot authenticate a stale checkpoint proof");
    check(r->receiver->finish(final, &error), "actual receiver completes digest and publishes once after historical reads");
    auto after = ControlCleanupReceiveHistory::read(f.journal, f.context.session_id, receiver, first.ordinal, &error);
    check(after && after->checkpoint() == first && after->evidence() == original && after->final_digest_observed() && !h->current(*f.journal),
        "final digest replaces the current effect but preserves earlier exact checkpoint evidence and invalidates stale chain points");
    check(f.finish() && r->cleanup.complete(), "original receiver and independent body/sidecar cleanup finish normally after reconstruction");
    auto terminal = ControlCleanupReceiveHistory::read(f.journal, f.context.session_id, receiver, 0, &error);
    check(terminal && terminal->checkpoint() == later && terminal->final_digest_observed(), "terminal cleanup retains readable original prefix evidence and grants no new receiver authority");
}
} // namespace
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0); actual_history_and_tampering(); return failures ? 1 : 0;
}
