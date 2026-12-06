#define NOMINMAX
#include <windows.h>
#include "chast/control_cleanup_receive_resume.h"
#include "chast/control_cleanup_file.h"
#include "chast/host_security.h"
#include <openssl/crypto.h>
#include <openssl/sha.h>
#include <algorithm>
#include <mutex>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
bool fail(std::string* error, const char* message) { if (error && error->empty()) *error = message; return false; }
void number(Bytes& b, uint64_t v) { for (unsigned n = 0; n != 8; ++n) b.push_back(static_cast<uint8_t>(v >> (8 * n))); }
void hash(Bytes& b, const Bytes& value) { std::array<uint8_t, 32> out{}; SHA256(value.data(), value.size(), out.data()); b.insert(b.end(), out.begin(), out.end()); }
}
struct ControlCleanupReceiveResume::Impl {
    std::shared_ptr<ControlCleanupReceiveResumeClaim> claim;
    std::shared_ptr<HostSecurity> security;
    std::function<int64_t()> clock;
    std::shared_ptr<detail::ReceiveResumeRevocation> revocation = std::make_shared<detail::ReceiveResumeRevocation>();
    struct Slot { std::shared_ptr<ControlCleanupFileJournal> journal; std::shared_ptr<IObservedFileObject> native; } body, sidecar;
    std::shared_ptr<ControlCleanupReceiveResume> retained;
    mutable std::mutex mutex;
    SHA256_CTX sha{};
    bool started = false, ready = false, digest_verified = false, cleaned = false, hash_live = false, retiring = false, cleanup_requested = false;
    bool receiver_bound = false, publication_attempted = false, published = false;
    bool pending = false, submitted = false;
    uint64_t sequence = 0, offset = 0, ordinal = 0;
    Bytes intent, result, proof, publication_proof, terminal;
    bool current(std::string* error) { return revocation->admitted() && claim->current(*security, clock(), error); }
    bool begin(Bytes value, bool cleanup, std::string* error) {
        if (pending || sequence == UINT64_MAX || (!cleanup && !current(error))) return fail(error, "resume hash/evidence owner is unresolved or its authority expired");
        intent = std::move(value); result.clear(); pending = true; submitted = false; ++sequence;
        return cleanup ? claim->journal()->cleanup_intent(claim->owner().session_id, claim->resource_id, sequence, intent, error) :
            claim->journal()->effect_intent(claim->owner().session_id, claim->resource_id, sequence, intent, error);
    }
    bool complete(Bytes value, std::string* error) {
        submitted = true; result = std::move(value);
        if (!claim->journal()->effect_result(claim->owner().session_id, claim->resource_id, sequence, result, error)) return false;
        pending = false; return true;
    }
    bool hash_call(uint8_t api, const Bytes& bytes, std::array<uint8_t, 32>* digest, bool cleanup, std::string* error) {
        Bytes call{'C','R','H','2',api}; number(call, sequence + 1); number(call, offset); number(call, bytes.size()); hash(call, bytes); hash(call, claim->evidence());
        if (!begin(std::move(call), cleanup, error)) return false;
        if (!cleanup && !current(error)) return fail(error, "resume hash admission closed while its intent was being persisted");
        submitted = true; int ok = 0;
        if (api == 1) { ok = SHA256_Init(&sha); hash_live = true; }
        else if (api == 2 && hash_live) ok = SHA256_Update(&sha, bytes.data(), bytes.size());
        else if (api == 3 && hash_live && digest) { auto copy = sha; ok = SHA256_Final(digest->data(), &copy); OPENSSL_cleanse(&copy, sizeof(copy)); }
        else if (api == 4) { OPENSSL_cleanse(&sha, sizeof(sha)); hash_live = false; ok = 1; }
        Bytes returned{'C','R','J','2',api,static_cast<uint8_t>(ok == 1)}; hash(returned, intent);
        if (api == 3 && ok == 1) returned.insert(returned.end(), digest->begin(), digest->end());
        if (!complete(std::move(returned), error)) return false;
        return ok == 1 || fail(error, "actual resume hash operation failed");
    }
    bool evidence_call(Bytes value, std::string* error) {
        if (!begin(std::move(value), false, error)) return false;
        if (!current(error)) return fail(error, "resume proof admission closed while its intent was being persisted");
        Bytes returned{'C','R','T','2'}; hash(returned, intent); return complete(std::move(returned), error);
    }
    bool open(Slot& slot, bool metadata, std::string* error) {
        const auto& h = claim->history();
        if (!current(error) || !slot.journal->bind_original()) return fail(error, "resume file could not bind its distinct original owner");
        auto observer = slot.journal->observer(); observer.retain_original = [&slot](auto owner) { slot.native = std::move(owner); return true; };
        auto value = create_observed_file_object(metadata ? h.sidecar_parent() : h.payload_parent(), metadata ? FileObjectMode::Source : FileObjectMode::Resume,
            metadata ? h.sidecar_leaf() : h.payload_leaf(), std::move(observer), error);
        if (!value || value != slot.native || !value->ready()) return false;
        const auto status = value->status();
        if (!status.identity_known || !status.identity.same_object(metadata ? h.sidecar_identity() : h.payload_identity()) ||
            status.identity.links != 1 || (status.identity.attributes & (0x10 | 0x400)))
            return fail(error, "resume file is replaced, linked or not the exact original plain object");
        return true;
    }
    bool reconcile(std::string* error) {
        if (claim->journal()->requires_reopen() && !claim->journal()->reconcile(error)) return false;
        const auto sessions = claim->journal()->sessions();
        const auto session = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == claim->owner(); });
        if (session == sessions.end()) return fail(error, "resume hash session disappeared");
        const auto resource = std::find_if(session->resources.begin(), session->resources.end(), [&](const auto& r) { return r.id == claim->resource_id; });
        if (resource == session->resources.end()) return fail(error, "resume hash resource disappeared");
        if (resource->prepared != claim->evidence()) return fail(error, "resume hash preparation changed");
        if (!retiring) {
            if (resource->disposition == ControlCleanupDisposition::Open) {
                if (!claim->journal()->retire(claim->owner().session_id, claim->resource_id, error)) return false;
            } else if (resource->disposition != ControlCleanupDisposition::Retiring)
                return fail(error, "resume hash retirement has an unexpected terminal outcome");
            retiring = true;
        }
        if (!pending) return true;
        if (submitted) {
            if (result.empty() || resource->effect_sequence != sequence || resource->effect_intent != intent || resource->effect_not_submitted)
                return fail(error, "resume hash original return no longer matches its exact intent");
            if (resource->effect_pending ? !claim->journal()->effect_result(claim->owner().session_id, claim->resource_id, sequence, result, error) : resource->effect_result != result)
                return fail(error, "resume hash original return is not confirmed");
        } else if (!claim->journal()->effect_not_submitted(claim->owner().session_id, claim->resource_id, sequence, intent, error)) return false;
        pending = false; return true;
    }
    bool close(Slot& slot, std::string* error) {
        if (slot.journal->verified()) return true;
        if (!slot.native) return slot.journal->retire_unused(error);
        slot.native->close_admission(); if (!slot.journal->begin_retirement(error)) return false;
        const auto status = slot.native->cleanup();
        if (!status.complete()) { if (error) *error = status.error.empty() ? "resume native file/anchors have not all closed" : status.error; return false; }
        return slot.journal->complete_retirement(status, error);
    }
};
ControlCleanupReceiveResume::ControlCleanupReceiveResume(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
ControlCleanupReceiveResume::~ControlCleanupReceiveResume() = default;
const ControlCleanupContext& ControlCleanupReceiveResume::context() const { return impl_->claim->owner(); }
const FileReceiveOfferBinding& ControlCleanupReceiveResume::offer() const { return impl_->claim->offer(); }
bool ControlCleanupReceiveResume::bind_receiver(const FileReceiveOfferBinding& offer, const std::filesystem::path& parent, std::function<bool()> cancelled, std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex); auto& p = *impl_;
    const auto normalized_parent = [](std::filesystem::path path) {
        path = path.lexically_normal();
        while (!path.has_filename() && path != path.root_path()) path = path.parent_path();
        return path.wstring();
    };
    const auto expected = normalized_parent(p.claim->history().payload_parent());
    const auto actual = normalized_parent(parent);
    if (p.receiver_bound || p.started || p.cleanup_requested || offer != p.claim->offer() || !parent.is_absolute() || actual.size() > INT_MAX || expected.size() > INT_MAX ||
        CompareStringOrdinal(actual.data(), static_cast<int>(actual.size()), expected.data(), static_cast<int>(expected.size()), TRUE) != CSTR_EQUAL || !p.current(error))
        return fail(error, "resumed receiver needs one exact current offer and its original pinned parent");
    p.revocation->cancelled = std::move(cancelled); p.receiver_bound = true; return true;
}
std::shared_ptr<ControlCleanupReceiveResume> ControlCleanupReceiveResume::allocate(
    const std::shared_ptr<ControlCleanupReceiveResumeClaim>& claim, const std::shared_ptr<HostSecurity>& security,
    std::function<int64_t()> clock, std::string* error) {
    if (error) error->clear(); if (!claim || !security || !clock || !claim->current(*security, clock(), error)) return {};
    auto p = std::make_unique<Impl>(); p->claim = claim; p->security = security; p->clock = std::move(clock);
    p->body.journal = ControlCleanupFileJournal::allocate_resume_file(claim, security, false, p->clock, p->revocation, error);
    p->sidecar.journal = ControlCleanupFileJournal::allocate_resume_file(claim, security, true, p->clock, p->revocation, error);
    if (!p->body.journal || !p->sidecar.journal) return {};
    bool unused = false; if (!claim->allocated_.compare_exchange_strong(unused, true)) { fail(error, "this durable resume claim already has its actual owner"); return {}; }
    auto value = std::shared_ptr<ControlCleanupReceiveResume>(new ControlCleanupReceiveResume(std::move(p))); value->impl_->retained = value; return value;
}
bool ControlCleanupReceiveResume::start(std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex); auto& p = *impl_; const auto& h = p.claim->history();
    if (p.started || p.cleaned || !p.current(error)) return fail(error, "resume owner was already used or its authority expired");
    p.started = true;
    if (!p.open(p.sidecar, true, error) || !p.open(p.body, false, error)) return false;
    const auto expected = h.sidecar_bytes(); const auto length = p.body.native->status().length;
    if (expected.empty() || p.sidecar.native->status().length != expected.size() || length < p.claim->checkpoint_offset() || length > p.claim->offer().size)
        return fail(error, "resume file length is outside its original acknowledged checkpoint and offer");
    Bytes metadata(expected.size()); size_t received = 0;
    if (!p.sidecar.native->read(metadata, received, error) || received != metadata.size() || metadata != expected)
        return fail(error, "resume sidecar bytes differ from the original CRM1 binding");
    Bytes none; if (!p.hash_call(1, none, nullptr, false, error)) return false;
    while (p.offset < p.claim->checkpoint_offset()) {
        Bytes bytes(static_cast<size_t>(std::min<uint64_t>(kFileObjectChunk, p.claim->checkpoint_offset() - p.offset)));
        if (!p.body.native->read(bytes, received, error) || received != bytes.size() || !p.hash_call(2, bytes, nullptr, false, error))
            return fail(error, "resume prefix read/hash was short or unconfirmed");
        p.offset += received;
    }
    std::array<uint8_t, 32> digest{};
    if (!p.hash_call(3, none, &digest, false, error) || digest != p.claim->checkpoint_digest())
        return fail(error, "the actual writable handle prefix no longer matches its acknowledged checkpoint");
    Bytes proof{'C','R','P','3'}; hash(proof, p.claim->evidence()); hash(proof, expected); number(proof, length); number(proof, p.offset);
    proof.insert(proof.end(), digest.begin(), digest.end());
    if (!p.evidence_call(std::move(proof), error) || !p.body.journal->confirm_resume_prefix(p.offset, digest, error) ||
        !p.body.native->truncate(p.offset, error) || !p.body.native->flush(error)) return false;
    p.ordinal = p.claim->checkpoint_ordinal(); p.ready = true; return true;
}
bool ControlCleanupReceiveResume::write(uint64_t offset, std::span<const uint8_t> bytes, std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex); auto& p = *impl_;
    if (!p.ready || p.cleaned || p.digest_verified || offset != p.offset || bytes.empty() || bytes.size() > kFileObjectChunk ||
        p.offset > p.claim->offer().size || bytes.size() > p.claim->offer().size - p.offset || !p.current(error)) return fail(error, "resume write is outside its exact current authorized offer position");
    p.ready = false; Bytes original(bytes.begin(), bytes.end()); size_t written = 0;
    if (!p.body.native->write(original, written, error) || written != original.size() || !p.hash_call(2, original, nullptr, false, error))
        return fail(error, "resume write/hash return is incomplete or unconfirmed; preserve its suffix");
    p.offset += written; p.ready = true; return true;
}
bool ControlCleanupReceiveResume::checkpoint(ControlCleanupReceiveResumeCheckpoint& out, std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex); auto& p = *impl_;
    if (!p.ready || p.cleaned || p.digest_verified || p.ordinal == UINT64_MAX || !p.current(error)) return fail(error, "resume checkpoint owner is not current");
    p.ready = false; Bytes none; std::array<uint8_t, 32> digest{};
    if (!p.body.native->refresh_identity(error) || !p.body.native->flush(error) || !p.hash_call(3, none, &digest, false, error)) return false;
    ControlCleanupReceiveResumeCheckpoint checkpoint; checkpoint.offer = p.claim->offer(); checkpoint.session = p.claim->owner().session_id;
    checkpoint.resource = p.claim->resource_id; checkpoint.file_object = p.body.journal->object_id(); checkpoint.file_resource = p.body.journal->resource_id();
    checkpoint.ordinal = p.ordinal + 1; checkpoint.offset = p.offset; checkpoint.prefix_digest = digest;
    Bytes native; if (!p.body.journal->resume_flush_evidence(p.offset, checkpoint.flush_sequence, native, error)) return false;
    Bytes record{'C','R','K','2'}; hash(record, p.claim->evidence()); number(record, checkpoint.ordinal); number(record, p.offset);
    hash(record, native); number(record, checkpoint.flush_sequence);
    record.insert(record.end(), digest.begin(), digest.end());
    checkpoint.evidence = record;
    if (!p.evidence_call(std::move(record), error)) return false;
    p.ordinal = checkpoint.ordinal; out = std::move(checkpoint); p.ready = true; return true;
}
bool ControlCleanupReceiveResume::finish(std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex); auto& p = *impl_;
    if (!p.ready || p.cleaned || p.digest_verified || p.offset != p.claim->offer().size || !p.current(error)) return fail(error, "resume final digest requires the complete current offer");
    p.ready = false; Bytes none; std::array<uint8_t, 32> digest{};
    if (!p.body.native->refresh_identity(error) || !p.body.native->flush(error) || !p.hash_call(3, none, &digest, false, error) || digest != p.claim->offer().digest)
        return fail(error, "resumed full-file digest does not match the original immutable offer");
    uint64_t flush_sequence = 0; Bytes native;
    if (!p.body.journal->resume_flush_evidence(p.offset, flush_sequence, native, error)) return false;
    p.proof = {'C','R','F','2'}; hash(p.proof, p.claim->evidence()); number(p.proof, p.offset); number(p.proof, p.ordinal);
    hash(p.proof, native); number(p.proof, flush_sequence);
    p.proof.insert(p.proof.end(), digest.begin(), digest.end());
    if (!p.evidence_call(p.proof, error)) return false;
    p.digest_verified = true; return true;
}
bool ControlCleanupReceiveResume::publish(std::string& final_path, std::string* error) {
    final_path.clear(); if (error) error->clear(); std::lock_guard lock(impl_->mutex); auto& p = *impl_;
    if (!p.digest_verified || p.cleaned || p.cleanup_requested || p.publication_attempted || !p.current(error))
        return fail(error, "resume publication requires the complete acknowledged current digest owner");
    if (!p.body.journal->confirm_resume_publication(error)) return false;
    p.publication_attempted = true;
    if (!p.body.native->publish(p.claim->offer().final_leaf, false, error)) return false;
    Bytes native; if (!p.body.journal->resume_publication_evidence(native, error)) return false;
    p.publication_proof = {'C','R','F','3'}; hash(p.publication_proof, p.claim->evidence()); hash(p.publication_proof, p.proof); hash(p.publication_proof, native);
    if (!p.evidence_call(p.publication_proof, error)) return false;
    p.published = true;
    const auto path = (std::filesystem::path(p.claim->history().payload_parent()) / p.claim->offer().final_leaf).u8string();
    final_path.assign(path.begin(), path.end()); return true;
}
bool ControlCleanupReceiveResume::cleanup(std::string* error) {
    if (error) error->clear(); const auto keep_alive = shared_from_this(); std::lock_guard lock(impl_->mutex); auto& p = *impl_;
    if (p.cleaned) return true; p.ready = false; p.cleanup_requested = true; p.revocation->closed.store(true);
    if (!p.reconcile(error)) return false;
    Bytes none; if (p.hash_live && !p.hash_call(4, none, nullptr, true, error)) return false;
    if (!p.close(p.sidecar, error) || !p.close(p.body, error)) return false;
    if (p.terminal.empty()) {
        const auto native = p.body.native ? p.body.native->status() : FileObjectCleanupStatus{};
        p.terminal = {'C','R','E','3',static_cast<uint8_t>(p.digest_verified),static_cast<uint8_t>(p.publication_attempted),static_cast<uint8_t>(p.published),
            static_cast<uint8_t>(native.published),static_cast<uint8_t>(native.publication_observed)};
        hash(p.terminal, p.claim->evidence()); hash(p.terminal, p.proof); hash(p.terminal, p.publication_proof);
        number(p.terminal, p.offset); number(p.terminal, p.ordinal); number(p.terminal, p.sequence);
    }
    const auto sessions = p.claim->journal()->sessions(); const auto session = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == p.claim->owner(); });
    if (session == sessions.end()) return fail(error, "resume cleanup session disappeared");
    const auto resource = std::find_if(session->resources.begin(), session->resources.end(), [&](const auto& r) { return r.id == p.claim->resource_id; });
    if (resource == session->resources.end()) return fail(error, "resume cleanup resource disappeared");
    if (resource->disposition == ControlCleanupDisposition::Verified ? resource->retirement_evidence != p.terminal :
        !p.claim->journal()->verify(p.claim->owner().session_id, p.claim->resource_id, p.terminal, error)) return false;
    if (!session->ended && !p.claim->journal()->end(p.claim->owner().session_id, error)) return false;
    p.cleaned = true; p.retained.reset(); return true;
}
FileCleanupStatus ControlCleanupReceiveResume::cleanup_status() const {
    std::unique_lock lock(impl_->mutex, std::try_to_lock); FileCleanupStatus s;
    s.observed = true; s.resource = "file_receive_resume"; s.transfer_id = impl_->claim->offer().transfer_id;
    const auto name = std::filesystem::path(impl_->claim->offer().final_leaf).u8string(); s.name.assign(name.begin(), name.end());
    if (!lock.owns_lock()) { s.in_progress = true; s.error = "original resumed receive call is still running"; return s; }
    const auto& p = *impl_; s.cleanup_requested = p.cleanup_requested; s.calls_drained = true;
    s.file_closed = s.hash_closed = s.artifacts_resolved = p.cleaned;
    if (p.cleaned) {
        const auto native = p.body.native ? p.body.native->status() : FileObjectCleanupStatus{};
        s.disposition = native.published ? FileCleanupDisposition::Published : native.opened ? FileCleanupDisposition::ResumePreserved : FileCleanupDisposition::NoFiles;
    } else if (p.cleanup_requested) s.error = "original resumed file/hash cleanup remains unconfirmed";
    return s;
}
bool ControlCleanupReceiveResume::ready() const { std::lock_guard lock(impl_->mutex); return impl_->ready && !impl_->cleaned && !impl_->revocation->closed.load(); }
void ControlCleanupReceiveResume::close_admission() { impl_->revocation->closed.store(true); }
bool ControlCleanupReceiveResume::digest_verified() const { std::lock_guard lock(impl_->mutex); return impl_->digest_verified; }
bool ControlCleanupReceiveResume::cleaned() const { std::lock_guard lock(impl_->mutex); return impl_->cleaned; }
uint64_t ControlCleanupReceiveResume::offset() const { std::lock_guard lock(impl_->mutex); return impl_->ready || impl_->digest_verified ? impl_->offset : 0; }
const Bytes& ControlCleanupReceiveResume::evidence() const { static const Bytes empty; std::lock_guard lock(impl_->mutex); return impl_->digest_verified ? impl_->proof : empty; }
bool ControlCleanupReceiveResume::published() const { std::lock_guard lock(impl_->mutex); return impl_->published; }
const Bytes& ControlCleanupReceiveResume::publication_evidence() const { static const Bytes empty; std::lock_guard lock(impl_->mutex); return impl_->published ? impl_->publication_proof : empty; }
} // namespace chast
