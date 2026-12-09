#include "chast/control_cleanup_recovery_lineage.h"
#include "control_cleanup_zero_effect.h"
#include <openssl/sha.h>
#include <algorithm>
#include <map>
#include <set>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
using Digest = std::array<uint8_t, 32>;
bool fail(std::string* error, const char* message) { if (error) *error = message; return false; }
void number(Bytes& b, uint64_t v, unsigned width = 8) { for (unsigned n = 0; n < width; ++n) b.push_back(static_cast<uint8_t>(v >> (8 * n))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 4); b.insert(b.end(), s.begin(), s.end()); }
void hash(Bytes& b, const Bytes& value) { Digest h{}; SHA256(value.data(), value.size(), h.data()); b.insert(b.end(), h.begin(), h.end()); }
void context(Bytes& b, const ControlCleanupContext& c) {
    text(b, c.store.host_id); text(b, c.store.host_fingerprint); text(b, c.store.owner_sid); text(b, c.runtime_id); text(b, c.session_id);
    number(b, c.connection_id); text(b, c.subject); b.insert(b.end(), c.revision.begin(), c.revision.end()); number(b, c.policy_serial);
    number(b, c.os_session_id, 4); number(b, c.process_id, 4); number(b, c.process_created);
}
void resource(Bytes& b, const ControlCleanupResource& r) {
    number(b, r.id); number(b, static_cast<uint8_t>(r.kind), 1); number(b, static_cast<uint8_t>(r.disposition), 1);
    number(b, r.effect_pending, 1); number(b, r.effect_not_submitted, 1); number(b, r.effect_sequence); number(b, r.cleanup_records_remaining);
    for (const auto* payload : {&r.prepared, &r.effect_intent, &r.effect_result, &r.retirement_evidence}) { number(b, payload->size()); hash(b, *payload); }
    text(b, r.recovery_session);
}
}
struct ControlCleanupRecoveryLineage::Impl {
    std::shared_ptr<const ControlCleanupJournalHistory> source;
    std::vector<const ControlCleanupSession*> sessions;
    std::vector<size_t> records;
    size_t resources = 0, pending = 0, abandoned = 0;
    bool verified = true;
    Bytes proof;
};
ControlCleanupRecoveryLineage::ControlCleanupRecoveryLineage(std::shared_ptr<const Impl> p) : impl_(std::move(p)) {}
std::shared_ptr<const ControlCleanupRecoveryLineage> ControlCleanupRecoveryLineage::read(
    std::shared_ptr<const ControlCleanupJournalHistory> source, const std::string& original, std::string* error) {
    if (error) error->clear();
    auto reject = [&](const char* message) -> std::shared_ptr<const ControlCleanupRecoveryLineage> { fail(error, message); return {}; };
    if (!source || original.empty()) return reject("recovery lineage needs a complete actual writer snapshot and original session");
    std::map<std::string, const ControlCleanupSession*> sessions;
    for (const auto& session : source->sessions()) sessions.emplace(session.context.session_id, &session);
    if (!sessions.contains(original)) return reject("recovery lineage original session is absent from the complete snapshot");
    std::map<std::string, std::string> parents;
    std::map<std::string, std::vector<std::string>> children;
    for (const auto& entry : source->records()) if (entry.operation.claim) {
        const auto& claim = *entry.operation.claim;
        if (entry.session != claim.owner.session_id || !sessions.contains(entry.session) || !sessions.contains(claim.original_session) ||
            sessions.at(entry.session)->context != claim.owner || !parents.emplace(entry.session, claim.original_session).second)
            return reject("recovery lineage has an inconsistent original/participant claim context");
        children[claim.original_session].push_back(entry.session);
    }
    if (parents.contains(original)) return reject("recovery lineage must start at the original transaction, not a recovery participant");
    auto p = std::make_shared<Impl>(); p->source = std::move(source);
    std::vector<std::string> pending{original}; std::set<std::string> selected{original};
    for (size_t n = 0; n < pending.size(); ++n) {
        const auto session = sessions.at(pending[n]);
        if (session->context.store != p->source->store() || session->context.subject != sessions.at(original)->context.subject)
            return reject("recovery lineage participant belongs to another host/store/account");
        for (const auto& child : children[pending[n]]) {
            if (!selected.insert(child).second) return reject("recovery lineage contains a repeated participant or cycle");
            pending.push_back(child);
        }
    }
    std::vector<const ControlCleanupSession*> all_sessions;
    all_sessions.reserve(p->source->sessions().size());
    for (const auto& session : p->source->sessions()) all_sessions.push_back(&session);
    std::vector<std::string> complete_scope, transaction_scope;
    std::string scope_error;
    if (!control_cleanup_detail::collect_adjudication_wallpaper_scope(
            all_sessions, original, complete_scope, transaction_scope, &scope_error))
        return reject(scope_error.c_str());
    if (std::set<std::string>(transaction_scope.begin(), transaction_scope.end()) != selected)
        return reject("recovery lineage claim tree differs from its fenced transaction inventory");
    const std::set<std::string> transaction_sessions(transaction_scope.begin(), transaction_scope.end());
    const std::set<std::string> sealed_sessions(complete_scope.begin(), complete_scope.end());
    for (const auto& id : complete_scope) {
        if (!transaction_sessions.contains(id) && (parents.contains(id) || !children[id].empty()))
            return reject("Wallpaper baseline dependency belongs to another adjudication tree");
        const auto session = sessions.find(id);
        if (session == sessions.end()) return reject("Wallpaper baseline dependency session is absent from the snapshot");
        p->sessions.push_back(session->second);
    }
    Bytes inventory{'C','S','I','1'}; number(inventory, p->sessions.size());
    for (const auto* session : p->sessions) {
        const auto is_transaction_session = transaction_sessions.contains(session->context.session_id);
        if ((is_transaction_session && session->recovery_root !=
                (session->context.session_id == original ? std::string{} : original)) ||
            (!is_transaction_session && !session->recovery_root.empty()) ||
            (!session->adjudication_session.empty() && !sealed_sessions.contains(session->adjudication_session)))
            return reject("recovery lineage omits a whole-transaction adjudicator or has another reconstructed root");
        context(inventory, session->context); number(inventory, session->ended, 1); text(inventory, session->recovery_root);
        text(inventory, session->adjudication_session); number(inventory, session->resources.size());
        p->verified &= session->verified();
        std::vector<const ControlCleanupResource*> ordered;
        for (const auto& r : session->resources) ordered.push_back(&r);
        std::sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) { return a->id < b->id; });
        for (const auto* r : ordered) {
            if (!r->recovery_session.empty() && !sealed_sessions.contains(r->recovery_session)) return reject("recovery lineage omits a resource's actual fence owner");
            ++p->resources; p->pending += r->effect_pending; p->abandoned += r->disposition == ControlCleanupDisposition::Abandoned;
            resource(inventory, *r);
        }
    }
    SHA256_CTX frames; SHA256_Init(&frames);
    for (size_t n = 0; n < p->source->records().size(); ++n) {
        const auto& entry = p->source->records()[n]; if (!sealed_sessions.contains(entry.session)) continue;
        if (entry.operation.claim && !entry.operation.claim->predecessor.empty() && !sealed_sessions.contains(entry.operation.claim->predecessor))
            return reject("recovery lineage predecessor belongs to another transaction");
        p->records.push_back(n); SHA256_Update(&frames, entry.frame.data(), entry.frame.size());
    }
    Digest frame_hash{}; SHA256_Final(frame_hash.data(), &frames);
    p->proof = {'C','S','L','1'}; text(p->proof, original); number(p->proof, p->source->sequence());
    p->proof.insert(p->proof.end(), p->source->head().begin(), p->source->head().end());
    number(p->proof, p->sessions.size()); number(p->proof, p->resources); number(p->proof, p->records.size());
    hash(p->proof, inventory); p->proof.insert(p->proof.end(), frame_hash.begin(), frame_hash.end());
    return std::shared_ptr<const ControlCleanupRecoveryLineage>(new ControlCleanupRecoveryLineage(std::move(p)));
}
const std::shared_ptr<const ControlCleanupJournalHistory>& ControlCleanupRecoveryLineage::source() const { return impl_->source; }
const ControlCleanupSession& ControlCleanupRecoveryLineage::original() const { return *impl_->sessions.front(); }
const std::vector<const ControlCleanupSession*>& ControlCleanupRecoveryLineage::sessions() const { return impl_->sessions; }
const std::vector<size_t>& ControlCleanupRecoveryLineage::source_records() const { return impl_->records; }
size_t ControlCleanupRecoveryLineage::resource_count() const { return impl_->resources; }
size_t ControlCleanupRecoveryLineage::pending_effects() const { return impl_->pending; }
size_t ControlCleanupRecoveryLineage::abandoned_resources() const { return impl_->abandoned; }
bool ControlCleanupRecoveryLineage::all_sessions_verified() const { return impl_->verified; }
bool ControlCleanupRecoveryLineage::current(const ControlCleanupJournal& journal) const { return journal.history_current(*impl_->source); }
const Bytes& ControlCleanupRecoveryLineage::evidence() const { return impl_->proof; }
std::shared_ptr<const ControlCleanupRecoveryProducerSet> ControlCleanupRecoveryProducerSet::observe(
    const std::shared_ptr<const ControlCleanupRecoveryLineage>& lineage, std::string* error) {
    if (error) error->clear();
    if (!lineage) { fail(error, "producer set needs the complete immutable recovery lineage"); return {}; }
    auto p = std::shared_ptr<ControlCleanupRecoveryProducerSet>(new ControlCleanupRecoveryProducerSet); p->lineage_ = lineage;
    p->proof_ = {'C','S','X','1'}; hash(p->proof_, lineage->evidence()); number(p->proof_, lineage->sessions().size());
    for (const auto* session : lineage->sessions()) {
        auto exited = ControlCleanupProducerExit::observe(session->context, error);
        if (!exited) return {};
        text(p->proof_, session->context.session_id); hash(p->proof_, exited->evidence()); p->exits_.push_back(std::move(exited));
    }
    return p;
}
bool ControlCleanupRecoveryProducerSet::current(const ControlCleanupJournal& journal) const {
    if (!lineage_->current(journal) || exits_.size() != lineage_->sessions().size()) return false;
    for (size_t n = 0; n < exits_.size(); ++n) if (!exits_[n]->matches(lineage_->sessions()[n]->context)) return false;
    return true;
}
}
