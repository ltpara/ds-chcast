#include "chast/control_cleanup_receive_verification.h"
#include "chast/control_cleanup_file.h"
#include "chast/host_security.h"
#include <openssl/crypto.h>
#include <openssl/sha.h>
#include <algorithm>
#include <mutex>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
bool fail(std::string* error, const char* message) { if (error) *error = message; return false; }
void number(Bytes& b, uint64_t v, unsigned width = 8) { for (unsigned n = 0; n < width; ++n) b.push_back(static_cast<uint8_t>(v >> (8 * n))); }
void hash(Bytes& b, const Bytes& value) { std::array<uint8_t, 32> out{}; SHA256(value.data(), value.size(), out.data()); b.insert(b.end(), out.begin(), out.end()); }
void identity(Bytes& b, const DirectoryIdentity& i) {
    number(b, i.volume); b.insert(b.end(), i.file_id.begin(), i.file_id.end()); number(b, i.created); number(b, i.attributes, 4); number(b, i.links, 4);
}
}
struct ControlCleanupReceiveVerification::Impl {
    std::shared_ptr<ControlCleanupReceiveRecoveryClaim> claim;
    std::shared_ptr<HostSecurity> security;
    std::function<int64_t()> clock;
    struct Slot {
        std::shared_ptr<ControlCleanupFileJournal> journal;
        std::shared_ptr<IObservedFileObject> native;
    } body, sidecar;
    std::shared_ptr<ControlCleanupReceiveVerification> retained;
    mutable std::mutex mutex;
    SHA256_CTX sha{};
    bool started = false, verified = false, cleaned = false, hash_live = false, retiring = false;
    bool pending = false, submitted = false;
    uint64_t sequence = 0, length = 0;
    Bytes intent, result, proof, terminal;
    bool current(std::string* error) { return claim->current(*security, clock(), error); }
    bool hash_call(uint8_t api, uint64_t offset, const Bytes& bytes, std::array<uint8_t, 32>* digest, bool cleanup, std::string* error) {
        if (pending || (!cleanup && !current(error))) return fail(error, "recovery hash owner is unresolved or its current authority was refused");
        intent = {'C','R','H','1',api}; number(intent, ++sequence); number(intent, offset); number(intent, bytes.size()); hash(intent, bytes);
        hash(intent, claim->evidence()); result.clear(); pending = true; submitted = false;
        const auto& owner = claim->owner();
        const bool saved = cleanup ? claim->journal()->cleanup_intent(owner.session_id, claim->resource_id, sequence, intent, error) :
            claim->journal()->effect_intent(owner.session_id, claim->resource_id, sequence, intent, error);
        if (!saved) return false;
        if (!cleanup && !current(error)) return fail(error, "recovery hash authority changed while its intent was being persisted");
        submitted = true; int ok = 0;
        if (api == 1) { ok = SHA256_Init(&sha); hash_live = true; }
        else if (api == 2 && hash_live) ok = SHA256_Update(&sha, bytes.data(), bytes.size());
        else if (api == 3 && hash_live && digest) ok = SHA256_Final(digest->data(), &sha);
        else if (api == 4) { OPENSSL_cleanse(&sha, sizeof(sha)); hash_live = false; ok = 1; }
        result = {'C','R','J','1',api,static_cast<uint8_t>(ok == 1)}; hash(result, intent);
        if (api == 3 && ok == 1) result.insert(result.end(), digest->begin(), digest->end());
        if (!claim->journal()->effect_result(owner.session_id, claim->resource_id, sequence, result, error)) return false;
        pending = false; return ok == 1 || fail(error, "actual recovery prefix hash call failed");
    }
    bool open(Slot& slot, bool metadata, std::string* error) {
        const auto& h = claim->history();
        if (!current(error) || !slot.journal->bind_original()) return fail(error, "recovery source could not bind its distinct original owner");
        auto observer = slot.journal->observer(); observer.retain_original = [&slot](auto original) { slot.native = std::move(original); return true; };
        auto value = create_observed_file_object(metadata ? h.sidecar_parent() : h.payload_parent(), FileObjectMode::Source,
            metadata ? h.sidecar_leaf() : h.payload_leaf(), std::move(observer), error);
        if (!value || value != slot.native || !value->ready()) return false;
        const auto status = value->status(); const auto& expected = metadata ? h.sidecar_identity() : h.payload_identity();
        if (!status.identity_known || !status.identity.same_object(expected) || status.identity.links != 1 || (status.identity.attributes & (0x10 | 0x400)))
            return fail(error, "reopened recovery file is replaced, linked or not the exact original plain object");
        return true;
    }
    bool reconcile_hash(std::string* error) {
        if (claim->journal()->requires_reopen() && !claim->journal()->reconcile(error)) return false;
        const auto sessions = claim->journal()->sessions();
        const auto session = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == claim->owner(); });
        if (session == sessions.end()) return fail(error, "recovery hash session disappeared");
        const auto found = std::find_if(session->resources.begin(), session->resources.end(), [&](const auto& r) { return r.id == claim->resource_id; });
        if (found == session->resources.end()) return fail(error, "recovery hash resource disappeared");
        if (found->prepared != claim->evidence()) return fail(error, "recovery hash preparation changed");
        if (!retiring) {
            if (found->disposition == ControlCleanupDisposition::Open) {
                if (!claim->journal()->retire(claim->owner().session_id, claim->resource_id, error)) return false;
            } else if (found->disposition != ControlCleanupDisposition::Retiring)
                return fail(error, "recovery hash retirement has an unexpected terminal outcome");
            retiring = true;
        }
        if (!pending) return true;
        if (submitted) {
            if (result.empty() || found->effect_sequence != sequence || found->effect_intent != intent || found->effect_not_submitted)
                return fail(error, "recovery hash original return no longer matches its pending intent");
            if (found->effect_pending ? !claim->journal()->effect_result(claim->owner().session_id, claim->resource_id, sequence, result, error) : found->effect_result != result)
                return fail(error, "recovery hash original result is not durably confirmed");
        } else if (!claim->journal()->effect_not_submitted(claim->owner().session_id, claim->resource_id, sequence, intent, error)) return false;
        pending = false; return true;
    }
    bool close(Slot& slot, std::string* error) {
        if (slot.journal->verified()) return true;
        if (!slot.native) return slot.journal->retire_unused(error);
        slot.native->close_admission();
        if (!slot.journal->begin_retirement(error)) return false;
        const auto status = slot.native->cleanup();
        if (!status.complete()) { if (error) *error = status.error.empty() ? "recovery native handles/anchors have not all closed" : status.error; return false; }
        return slot.journal->complete_retirement(status, error);
    }
};
ControlCleanupReceiveVerification::ControlCleanupReceiveVerification(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
ControlCleanupReceiveVerification::~ControlCleanupReceiveVerification() = default;
bool ControlCleanupReceiveVerification::resume_ready(const ControlCleanupJournal& journal, const std::string& fence) const {
    std::lock_guard lock(impl_->mutex); const auto& p = *impl_;
    if (!p.verified || !p.cleaned || p.proof.empty() || p.terminal.empty() || p.claim->journal().get() != &journal ||
        (p.claim->grant_->request_.resumed ? !p.claim->grant_->request_.resumed->preserved_for_claim(journal, fence, p.claim->owner().session_id) :
            !p.claim->history().preserved_for_claim(journal, fence))) return false;
    const auto sessions = journal.sessions();
    const auto found = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == p.claim->owner(); });
    if (found == sessions.end() || !found->ended || !found->verified()) return false;
    const auto resource = std::find_if(found->resources.begin(), found->resources.end(), [](const auto& r) { return r.id == ControlCleanupReceiveRecoveryClaim::resource_id; });
    return resource != found->resources.end() && resource->prepared == p.claim->evidence() && resource->retirement_evidence == p.terminal;
}
ControlCleanupReceiveRecoveryRequest ControlCleanupReceiveVerification::resume_request(const ControlCleanupContext& owner) const {
    std::lock_guard lock(impl_->mutex); auto request = impl_->claim->grant_->request_; request.owner = owner; request.offer = impl_->claim->offer(); return request;
}
std::string ControlCleanupReceiveVerification::recovery_session() const { return impl_->claim->owner().session_id; }
ControlCleanupContext ControlCleanupReceiveVerification::recovery_context() const { return impl_->claim->owner(); }
std::vector<uint8_t> ControlCleanupReceiveVerification::terminal_evidence() const { std::lock_guard lock(impl_->mutex); return impl_->terminal; }
std::shared_ptr<ControlCleanupReceiveVerification> ControlCleanupReceiveVerification::allocate(
    const std::shared_ptr<ControlCleanupReceiveRecoveryClaim>& claim, const std::shared_ptr<HostSecurity>& security,
    std::function<int64_t()> clock, std::string* error) {
    if (error) error->clear();
    if (!claim || !security || !clock || !claim->current(*security, clock(), error)) return {};
    auto p = std::make_unique<Impl>(); p->claim = claim; p->security = security; p->clock = std::move(clock);
    p->body.journal = ControlCleanupFileJournal::allocate_recovery_source(claim, security, false, p->clock, error);
    p->sidecar.journal = ControlCleanupFileJournal::allocate_recovery_source(claim, security, true, p->clock, error);
    if (!p->body.journal || !p->sidecar.journal) return {};
    bool unused = false;
    if (!claim->verification_allocated_.compare_exchange_strong(unused, true)) { fail(error, "this durable claim already has its original verification owner"); return {}; }
    auto value = std::shared_ptr<ControlCleanupReceiveVerification>(new ControlCleanupReceiveVerification(std::move(p)));
    value->impl_->retained = value; return value;
}
bool ControlCleanupReceiveVerification::run(std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex); auto& p = *impl_; const auto& h = p.claim->history();
    if (p.started || p.cleaned || !p.current(error)) return fail(error, "recovery verification is already used or its authority is stale");
    p.started = true;
    if (!p.open(p.body, false, error) || !p.open(p.sidecar, true, error)) return false;
    // Capture current lengths through separately journaled original queries.
    const auto body_history = p.claim->journal()->resource_history(p.claim->owner().session_id, p.body.journal->resource_id(), error);
    const auto sidecar_history = p.claim->journal()->resource_history(p.claim->owner().session_id, p.sidecar.journal->resource_id(), error);
    // Lengths come from the retained original QueryIdentity results.
    if (!body_history || !sidecar_history) return false;
    p.length = p.body.native->status().length;
    const auto expected = h.sidecar_bytes();
    if (expected.empty() || p.sidecar.native->status().length != expected.size() || p.length < p.claim->checkpoint_offset() || p.length > p.claim->offer().size)
        return fail(error, "actual recovery file length does not match the sidecar or bounded original checkpoint");
    Bytes metadata(expected.size()); size_t received = 0;
    if (!p.sidecar.native->read(metadata, received, error) || received != metadata.size() || metadata != expected)
        return fail(error, "actual CRM1 sidecar bytes do not match the original durable payload binding");
    Bytes none; if (!p.hash_call(1, 0, none, nullptr, false, error)) return false;
    uint64_t offset = 0;
    while (offset < p.claim->checkpoint_offset()) {
        Bytes bytes(static_cast<size_t>(std::min<uint64_t>(kFileObjectChunk, p.claim->checkpoint_offset() - offset)));
        received = 0;
        if (!p.body.native->read(bytes, received, error) || received != bytes.size()) return fail(error, "actual recovery prefix read was short or unconfirmed");
        if (!p.hash_call(2, offset, bytes, nullptr, false, error)) return false;
        offset += received;
    }
    std::array<uint8_t, 32> digest{};
    if (!p.hash_call(3, offset, none, &digest, false, error) || digest != p.claim->checkpoint_digest())
        return fail(error, "actual recovery prefix SHA-256 does not match the exact acknowledged checkpoint");
    p.proof = {'C','R','F',static_cast<uint8_t>(p.claim->restarted() ? '4' : '1')}; hash(p.proof, p.claim->evidence()); hash(p.proof, h.evidence()); hash(p.proof, expected);
    if (p.claim->restarted()) hash(p.proof, p.claim->grant_->request_.resumed->evidence());
    identity(p.proof, p.body.native->status().identity); identity(p.proof, p.sidecar.native->status().identity);
    number(p.proof, p.length); number(p.proof, offset); p.proof.insert(p.proof.end(), digest.begin(), digest.end());
    const auto& owner = p.claim->owner();
    p.intent = {'C','R','S','1'}; hash(p.intent, p.proof); ++p.sequence; p.pending = true; p.submitted = false; p.result.clear();
    if (!p.current(error) || !p.claim->journal()->effect_intent(owner.session_id, p.claim->resource_id, p.sequence, p.intent, error)) return false;
    if (!p.current(error)) return fail(error, "recovery prefix authority changed while its confirmation intent was being persisted");
    p.submitted = true; p.result = {'C','R','T','1'}; hash(p.result, p.intent); hash(p.result, p.proof);
    if (!p.claim->journal()->effect_result(owner.session_id, p.claim->resource_id, p.sequence, p.result, error)) return false;
    p.pending = false; p.verified = true; return true;
}
bool ControlCleanupReceiveVerification::cleanup(std::string* error) {
    if (error) error->clear(); const auto keep_alive = shared_from_this(); std::lock_guard lock(impl_->mutex); auto& p = *impl_;
    if (p.cleaned) return true;
    if (!p.reconcile_hash(error)) return false;
    Bytes none;
    if (p.hash_live && !p.hash_call(4, 0, none, nullptr, true, error)) return false;
    if (!p.close(p.sidecar, error) || !p.close(p.body, error)) return false;
    if (p.terminal.empty()) {
        p.terminal = {'C','R','E',static_cast<uint8_t>(p.claim->restarted() ? '4' : '1'),static_cast<uint8_t>(p.verified)}; hash(p.terminal, p.claim->evidence()); hash(p.terminal, p.proof);
        number(p.terminal, p.body.journal->resource_id()); number(p.terminal, p.sidecar.journal->resource_id()); number(p.terminal, p.sequence);
    }
    const auto sessions = p.claim->journal()->sessions(); const auto found = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == p.claim->owner(); });
    if (found == sessions.end()) return fail(error, "recovery cleanup session disappeared");
    const auto resource = std::find_if(found->resources.begin(), found->resources.end(), [&](const auto& r) { return r.id == p.claim->resource_id; });
    if (resource == found->resources.end()) return false;
    if (resource->disposition == ControlCleanupDisposition::Verified ? resource->retirement_evidence != p.terminal :
        !p.claim->journal()->verify(p.claim->owner().session_id, p.claim->resource_id, p.terminal, error)) return false;
    if (!found->ended && !p.claim->journal()->end(p.claim->owner().session_id, error)) return false;
    p.cleaned = true; p.retained.reset(); return true;
}
bool ControlCleanupReceiveVerification::verified() const { std::lock_guard lock(impl_->mutex); return impl_->verified; }
bool ControlCleanupReceiveVerification::cleaned() const { std::lock_guard lock(impl_->mutex); return impl_->cleaned; }
uint64_t ControlCleanupReceiveVerification::observed_length() const { std::lock_guard lock(impl_->mutex); return impl_->length; }
const Bytes& ControlCleanupReceiveVerification::evidence() const { static const Bytes empty; return impl_->verified ? impl_->proof : empty; }
}
