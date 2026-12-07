#include "chast/control_cleanup_barrier.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <openssl/sha.h>
#include <map>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
bool fail(std::string* error, const char* text) { if (error) *error = text; return false; }
void number(Bytes& b, uint64_t v, unsigned width = 8) { for (unsigned n = 0; n != width; ++n) b.push_back(static_cast<uint8_t>(v >> (8 * n))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 2); b.insert(b.end(), s.begin(), s.end()); }
void hash(Bytes& b, const Bytes& value) { std::array<uint8_t, 32> digest{}; SHA256(value.data(), value.size(), digest.data()); b.insert(b.end(), digest.begin(), digest.end()); }
bool nonce(const std::string& s) { return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }); }
bool kind_ok(ControlCleanupResourceKind k) { return k == ControlCleanupResourceKind::ClipboardStaging || k == ControlCleanupResourceKind::FileReceive || k == ControlCleanupResourceKind::FileSource; }
void member(Bytes& b, const CleanupBarrierMember& m) { number(b, m.resource); text(b, m.object); number(b, static_cast<uint8_t>(m.kind), 1); }
struct Reader {
    const Bytes& bytes; size_t at = 0; bool good = true;
    uint64_t number(unsigned width = 8) {
        if (!good || width > bytes.size() - at) { good = false; return 0; }
        uint64_t value = 0; for (unsigned n = 0; n != width; ++n) value |= uint64_t(bytes[at++]) << (8 * n); return value;
    }
    Bytes blob(unsigned width = 2) { const auto size = number(width); if (!good || size > bytes.size() - at) { good = false; return {}; } Bytes out(bytes.begin() + at, bytes.begin() + at + size); at += static_cast<size_t>(size); return out; }
    std::string string() { const auto b = blob(); return {b.begin(), b.end()}; }
    bool done() const { return good && at == bytes.size(); }
};
bool barrier_member(const Bytes& bytes, CleanupBarrierMember& out) {
    if (bytes.size() < 4 || !std::equal(bytes.begin(), bytes.begin() + 4, "CBI1")) return false;
    Reader r{bytes, 4}; out.resource = r.number(); out.object = r.string(); out.kind = static_cast<CleanupBarrierMemberKind>(r.number(1));
    return r.done() && out.resource >= 64 && nonce(out.object) &&
        out.kind >= CleanupBarrierMemberKind::Directory && out.kind <= CleanupBarrierMemberKind::SourceReader;
}
bool barrier_result(const Bytes& bytes, const CleanupBarrierMember& member_value) {
    Bytes expected{'C','B','R','1'}; member(expected, member_value);
    return bytes == expected;
}
}
bool valid_cleanup_barrier_ref(const CleanupBarrierRef& r) { return r.resource >= 64 && nonce(r.object); }
struct ControlCleanupBarrierJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    ControlCleanupResourceKind kind;
    CleanupBarrierRef ref;
    uint64_t generation = 0, sequence = 0;
    std::function<CleanupBarrierProof()> reader;
    std::vector<CleanupBarrierMember> members;
    std::optional<CleanupBarrierMember> pending;
    Bytes preparation, intent, result, terminal;
    bool attempted = false, acknowledged = false, sealed = false, polling = false;
    std::atomic<bool> done{false};
    mutable std::mutex mutex;
    bool snapshot(ControlCleanupResource& out, bool& exists, std::string* error) {
        exists = false;
        if (journal->requires_reopen() && !journal->reconcile(error)) return false;
        const auto sessions = journal->sessions(); const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context; });
        if (s == sessions.end()) return fail(error, "original lifetime barrier session disappeared");
        const auto found = std::find_if(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == ref.resource; });
        if (found == s->resources.end()) return true;
        if (found->kind != kind || found->prepared != preparation || found->disposition == ControlCleanupDisposition::Abandoned)
            return fail(error, "original lifetime barrier preparation was replaced or abandoned");
        out = *found; exists = true; return true;
    }
    bool reconcile_registration(std::string* error) {
        if (!pending) return true;
        ControlCleanupResource saved; bool exists;
        if (!snapshot(saved, exists, error) || !exists || saved.disposition != ControlCleanupDisposition::Open) return false;
        if (saved.effect_sequence == sequence) {
            if (saved.effect_pending || !journal->effect_intent(context.session_id, ref.resource, sequence + 1, intent, error)) return false;
            if (!snapshot(saved, exists, error) || !exists) return false;
        }
        if (saved.effect_sequence != sequence + 1 || saved.effect_intent != intent || saved.effect_not_submitted)
            return fail(error, "lifetime barrier registration conflicts with its original member");
        if (saved.effect_pending) { if (!journal->effect_result(context.session_id, ref.resource, sequence + 1, result, error)) return false; }
        else if (saved.effect_result != result) return fail(error, "lifetime barrier registration result changed");
        members.push_back(*pending); pending.reset(); ++sequence; intent.clear(); result.clear(); return true;
    }
    bool ensure_preparation(std::string* error) {
        ControlCleanupResource saved; bool exists;
        if (!snapshot(saved, exists, error)) return false;
        if (!exists) {
            if (acknowledged || sequence || pending) return fail(error, "acknowledged lifetime barrier disappeared");
            if (!journal->prepare_with_cleanup(context.session_id, ref.resource, kind, preparation, 16, error)) return false;
        }
        acknowledged = true; return reconcile_registration(error);
    }
    Bytes proof(const Bytes& actual) const {
        Bytes b{'C','B','T','1'}; number(b, ref.resource); text(b, ref.object); number(b, generation); number(b, static_cast<uint8_t>(kind), 1);
        Bytes membership; for (const auto& m : members) member(membership, m);
        std::array<uint8_t, 32> digest{}; SHA256(membership.data(), membership.size(), digest.data());
        number(b, members.size(), 4); b.insert(b.end(), digest.begin(), digest.end());
        number(b, actual.size(), 2); b.insert(b.end(), actual.begin(), actual.end()); return b;
    }
};
ControlCleanupBarrierJournal::ControlCleanupBarrierJournal(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
ControlCleanupBarrierJournal::~ControlCleanupBarrierJournal() = default;
std::shared_ptr<ControlCleanupBarrierJournal> ControlCleanupBarrierJournal::allocate(std::shared_ptr<ControlCleanupJournal> journal,
    const ControlCleanupContext& context, uint64_t resource, ControlCleanupResourceKind kind, uint64_t generation,
    std::function<CleanupBarrierProof()> reader, std::string* error) {
    if (error) error->clear();
    if (!journal || resource < 64 || !kind_ok(kind) || !generation || !reader) { fail(error, "lifetime barrier lacks its original generation/scope/reader"); return {}; }
    const auto sessions = journal->sessions(); const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context && !s.ended; });
    if (s == sessions.end() || std::any_of(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; }) ||
        std::none_of(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == 16 + static_cast<uint8_t>(kind) && r.kind == kind &&
            r.disposition == ControlCleanupDisposition::Open && r.effect_pending && r.effect_sequence == 1 && r.effect_intent == Bytes({'C','S','I','1',static_cast<uint8_t>(kind)}); })) {
        fail(error, "lifetime barrier has no original application intent"); return {};
    }
    auto p = std::make_unique<Impl>(); p->journal = std::move(journal); p->context = context; p->kind = kind;
    p->ref = {resource, generate_control_cleanup_id()}; p->generation = generation; p->reader = std::move(reader);
    if (!valid_cleanup_barrier_ref(p->ref)) { fail(error, "lifetime barrier nonce is unavailable"); return {}; }
    p->preparation = {'C','B','P','1'}; number(p->preparation, resource); text(p->preparation, p->ref.object); number(p->preparation, generation); number(p->preparation, static_cast<uint8_t>(kind), 1);
    return std::shared_ptr<ControlCleanupBarrierJournal>(new ControlCleanupBarrierJournal(std::move(p)));
}
bool ControlCleanupBarrierJournal::prepare(std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex);
    if (impl_->attempted || impl_->sealed || impl_->done) return fail(error, "lifetime barrier preparation was already attempted");
    impl_->attempted = true; return impl_->ensure_preparation(error);
}
bool ControlCleanupBarrierJournal::register_original(CleanupBarrierMember m, std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex);
    if (!impl_->attempted || !impl_->acknowledged || impl_->sealed || impl_->done || impl_->pending || m.resource < 64 || !nonce(m.object) ||
        m.resource == impl_->ref.resource || m.object == impl_->ref.object ||
        (m.kind != CleanupBarrierMemberKind::Directory && m.kind != CleanupBarrierMemberKind::File && m.kind != CleanupBarrierMemberKind::Access && m.kind != CleanupBarrierMemberKind::AccessScope && m.kind != CleanupBarrierMemberKind::SourceReader) || impl_->members.size() >= 16384 ||
        std::any_of(impl_->members.begin(), impl_->members.end(), [&](const auto& old) { return old.resource == m.resource || old.object == m.object; }))
        return fail(error, "lifetime barrier member is foreign, duplicated, unacknowledged or closed");
    impl_->pending = std::move(m); impl_->intent = {'C','B','I','1'}; member(impl_->intent, *impl_->pending);
    impl_->result = {'C','B','R','1'}; member(impl_->result, *impl_->pending); return impl_->reconcile_registration(error);
}
bool ControlCleanupBarrierJournal::ready_for(const CleanupBarrierMember& m) const {
    std::lock_guard lock(impl_->mutex);
    return impl_->acknowledged && !impl_->sealed && !impl_->pending && !impl_->done && std::find(impl_->members.begin(), impl_->members.end(), m) != impl_->members.end();
}
bool ControlCleanupBarrierJournal::belongs_to(const std::shared_ptr<ControlCleanupJournal>& journal, const ControlCleanupContext& context, ControlCleanupResourceKind kind) const {
    return impl_->journal == journal && impl_->context == context && impl_->kind == kind;
}
void ControlCleanupBarrierJournal::seal() { std::lock_guard lock(impl_->mutex); impl_->sealed = true; }
bool ControlCleanupBarrierJournal::poll(std::string* error) {
    if (error) error->clear(); std::function<CleanupBarrierProof()> reader;
    {
        std::lock_guard lock(impl_->mutex); if (impl_->done) return true;
        if (!impl_->attempted || impl_->polling || !impl_->ensure_preparation(error)) return false;
        if (!impl_->sealed) return false;
        if (impl_->terminal.empty()) { impl_->polling = true; reader = impl_->reader; }
    }
    CleanupBarrierProof proof;
    if (reader) { try { proof = reader(); } catch (...) {} }
    std::lock_guard lock(impl_->mutex); if (reader) impl_->polling = false;
    if (impl_->terminal.empty()) {
        if (!proof.observed || !proof.complete || proof.evidence.empty() || proof.evidence.size() > 8192)
            return fail(error, "the original lifetime calls have not proved their exit");
        impl_->terminal = impl_->proof(proof.evidence);
    }
    ControlCleanupResource saved; bool exists;
    if (!impl_->snapshot(saved, exists, error) || !exists || saved.effect_pending || saved.effect_sequence != impl_->sequence) return false;
    if (saved.disposition == ControlCleanupDisposition::Verified) {
        if (saved.retirement_evidence != impl_->terminal) return fail(error, "lifetime barrier final proof conflicts with its original observation");
    } else {
        if (saved.disposition == ControlCleanupDisposition::Open && !impl_->journal->retire(impl_->context.session_id, impl_->ref.resource, error)) return false;
        if (!impl_->journal->verify(impl_->context.session_id, impl_->ref.resource, impl_->terminal, error)) return false;
    }
    impl_->reader = {}; impl_->done = true; return true;
}
bool ControlCleanupBarrierJournal::verified() const { return impl_->done.load(); }
CleanupBarrierRef ControlCleanupBarrierJournal::reference() const { return impl_->ref; }
std::vector<uint8_t> ControlCleanupBarrierJournal::evidence() const { std::lock_guard lock(impl_->mutex); return impl_->done ? impl_->terminal : Bytes{}; }

struct ControlCleanupBarrierHistory::Impl {
    std::shared_ptr<const ControlCleanupResourceHistory> original;
    CleanupBarrierRef reference;
    uint64_t generation = 0;
    ControlCleanupResourceKind kind = ControlCleanupResourceKind::ClipboardStaging;
    std::vector<CleanupBarrierMember> members;
    Bytes terminal, evidence;
    bool complete = false;
};
ControlCleanupBarrierHistory::ControlCleanupBarrierHistory(std::shared_ptr<const Impl> p) : impl_(std::move(p)) {}
std::shared_ptr<const ControlCleanupBarrierHistory> ControlCleanupBarrierHistory::read(
    const std::shared_ptr<const ControlCleanupJournalHistory>& source, const std::string& session,
    uint64_t resource, std::string* error) {
    if (error) error->clear();
    auto reject = [&](const char* message) -> std::shared_ptr<const ControlCleanupBarrierHistory> { return fail(error, message), nullptr; };
    if (!source || !resource) return reject("barrier history needs an exact immutable source");
    const auto history = source->resource_history(session, resource, error);
    if (!history || history->resource().kind != ControlCleanupResourceKind::ClipboardStaging) return {};
    if (history->resource().prepared.size() < 4 || !std::equal(history->resource().prepared.begin(), history->resource().prepared.begin() + 4, "CBP1"))
        return reject("original resource is not a canonical lifetime barrier");
    Reader preparation{history->resource().prepared, 4};
    auto p = std::make_shared<Impl>(); p->original = history; p->reference.resource = preparation.number(); p->reference.object = preparation.string();
    p->generation = preparation.number(); p->kind = static_cast<ControlCleanupResourceKind>(preparation.number(1));
    if (!preparation.done() || p->reference.resource != resource || !valid_cleanup_barrier_ref(p->reference) || !p->generation || !kind_ok(p->kind))
        return reject("original lifetime barrier preparation is not canonical");

    std::map<uint64_t, CleanupBarrierMember> pending;
    for (const auto& record : history->records()) {
        if (record.kind == ControlCleanupRecordKind::Intent) {
            CleanupBarrierMember m;
            if (!barrier_member(record.data, m) || !pending.emplace(record.effect_sequence, m).second) return reject("lifetime barrier has a duplicate or malformed registration");
            p->members.push_back(m);
        } else if (record.kind == ControlCleanupRecordKind::Result) {
            const auto found = pending.find(record.effect_sequence);
            if (found == pending.end() || !barrier_result(record.data, found->second)) return reject("lifetime barrier registration result is missing or changed");
            pending.erase(found);
        }
    }
    p->complete = pending.empty() && !history->resource().effect_pending && !history->resource().effect_not_submitted;
    if (!p->complete) return reject("lifetime barrier has an unresolved registration effect");

    const auto& terminal = history->resource().retirement_evidence;
    if (history->resource().disposition == ControlCleanupDisposition::Verified) {
        if (terminal.size() < 4 || !std::equal(terminal.begin(), terminal.begin() + 4, "CBT1")) return reject("verified lifetime barrier has an unknown terminal proof");
        Reader t{terminal, 4}; const auto id = t.number(); const auto object = t.string(); const auto generation = t.number();
        const auto scope = static_cast<ControlCleanupResourceKind>(t.number(1)); const auto count = t.number(4);
        Bytes membership;
        if (!t.good || 32 > terminal.size() - t.at) t.good = false;
        else { membership.assign(terminal.begin() + t.at, terminal.begin() + t.at + 32); t.at += 32; }
        const auto actual = t.blob(2);
        Bytes members; for (const auto& m : p->members) member(members, m); std::array<uint8_t, 32> digest{}; SHA256(members.data(), members.size(), digest.data());
        if (!t.done() || id != resource || object != p->reference.object || generation != p->generation || scope != p->kind || count != p->members.size() || membership.size() != digest.size() || !std::equal(membership.begin(), membership.end(), digest.begin()) || actual.empty() || actual.size() > 8192)
            return reject("verified lifetime barrier terminal proof conflicts with its canonical registrations");
        p->terminal = terminal;
    }
    p->evidence = {'C','B','H','1'}; text(p->evidence, session); number(p->evidence, resource); hash(p->evidence, history->resource().prepared);
    number(p->evidence, p->members.size()); for (const auto& m : p->members) member(p->evidence, m); hash(p->evidence, p->terminal);
    return std::shared_ptr<const ControlCleanupBarrierHistory>(new ControlCleanupBarrierHistory(std::move(p)));
}
const ControlCleanupResourceHistory& ControlCleanupBarrierHistory::original() const { return *impl_->original; }
const CleanupBarrierRef& ControlCleanupBarrierHistory::reference() const { return impl_->reference; }
uint64_t ControlCleanupBarrierHistory::generation() const { return impl_->generation; }
ControlCleanupResourceKind ControlCleanupBarrierHistory::kind() const { return impl_->kind; }
const std::vector<CleanupBarrierMember>& ControlCleanupBarrierHistory::members() const { return impl_->members; }
bool ControlCleanupBarrierHistory::registrations_complete() const { return impl_->complete; }
const std::vector<uint8_t>& ControlCleanupBarrierHistory::terminal() const { return impl_->terminal; }
const std::vector<uint8_t>& ControlCleanupBarrierHistory::evidence() const { return impl_->evidence; }
} // namespace chast
