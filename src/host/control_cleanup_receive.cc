#include "chast/control_cleanup_receive.h"
#include "chast/file_owner.h"
#include "chast/control_cleanup_barrier.h"
#include "chast/control_cleanup_file.h"
#include <openssl/sha.h>
#include <algorithm>
#include <atomic>
#include <mutex>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
bool fail(std::string* e, const char* s) { if (e) *e = s; return false; }
void number(Bytes& b, uint64_t v, unsigned width = 8) { for (unsigned n = 0; n != width; ++n) b.push_back(static_cast<uint8_t>(v >> (8 * n))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 2); b.insert(b.end(), s.begin(), s.end()); }
bool nonce(const std::string& s) { return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }); }
void hash(Bytes& b, const Bytes& input) { std::array<uint8_t, 32> h{}; SHA256(input.data(), input.size(), h.data()); b.insert(b.end(), h.begin(), h.end()); }
}
bool encode_file_receive_binding(const FileReceiveBinding& p, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (p.resource < 64 || p.file_resource < 64 || p.resource == p.file_resource || !nonce(p.object) || !nonce(p.file_object) ||
        p.object == p.file_object || !p.offer.transfer_id || !nonce(p.offer.generation) || p.offer.size > INT64_MAX ||
        !valid_file_object_leaf(p.offer.final_leaf) || !valid_cleanup_barrier_ref(p.barrier) || p.barrier.resource == p.resource ||
        p.barrier.resource == p.file_resource || p.barrier.object == p.object || p.barrier.object == p.file_object)
        return fail(error, "receive binding lacks its distinct original receiver/file/barrier and exact offer");
    Bytes b{'C','R','B','1'}; number(b, p.resource); text(b, p.object); number(b, p.file_resource); text(b, p.file_object);
    number(b, p.offer.transfer_id, 4); text(b, p.offer.generation); number(b, p.offer.size); b.insert(b.end(), p.offer.digest.begin(), p.offer.digest.end());
    number(b, p.offer.final_leaf.size(), 2); for (auto c : p.offer.final_leaf) number(b, static_cast<uint16_t>(c), 2);
    number(b, p.barrier.resource); text(b, p.barrier.object); if (p.sidecar_required) { b[3] = '2'; number(b, 1, 1); } out.swap(b); return true;
}
bool encode_file_receive_sidecar(const FileReceiveSidecarBinding& p, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear(); Bytes binding;
    const auto& id = p.payload_identity;
    if (!p.receive.sidecar_required || !encode_file_receive_binding(p.receive, binding, error) || !id.created || id.links != 1 ||
        (id.attributes & (0x10 | 0x400)) || std::none_of(id.file_id.begin(), id.file_id.end(), [](auto c) { return c; }) ||
        std::none_of(p.payload_preparation.begin(), p.payload_preparation.end(), [](auto c) { return c; }) ||
        p.payload_parent.empty() || p.payload_parent.size() > 14000 || !std::filesystem::path(p.payload_parent).is_absolute())
        return fail(error, "sidecar lacks its original receiver, plain payload identity and preparation");
    for (size_t n = 0; n < p.payload_parent.size(); ++n) { const auto c = static_cast<uint32_t>(p.payload_parent[n]);
        if (!c || c > 0xffff || (c >= 0xdc00 && c <= 0xdfff) ||
            (c >= 0xd800 && c <= 0xdbff && (++n == p.payload_parent.size() || p.payload_parent[n] < 0xdc00 || p.payload_parent[n] > 0xdfff)))
            return fail(error, "sidecar payload parent is not canonical UTF-16");
    }
    Bytes b{'C','R','M','1'}; number(b, binding.size(), 2); b.insert(b.end(), binding.begin(), binding.end());
    number(b, id.volume); b.insert(b.end(), id.file_id.begin(), id.file_id.end()); number(b, id.created); number(b, id.attributes, 4); number(b, id.links, 4);
    number(b, p.payload_parent.size(), 2); for (auto c : p.payload_parent) number(b, static_cast<uint16_t>(c), 2);
    b.insert(b.end(), p.payload_preparation.begin(), p.payload_preparation.end());
    if (b.size() > 32768) return fail(error, "sidecar exceeds its durable metadata bound"); out.swap(b); return true;
}
bool encode_file_receive_checkpoint(const FileReceiveCheckpoint& p, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear(); Bytes binding;
    if (!p.binding.sidecar_required || !encode_file_receive_binding(p.binding, binding, error) || !p.ordinal ||
        p.ordinal > kMaxReceiveCheckpoints || p.offset > p.binding.offer.size || !p.flush_sequence ||
        std::none_of(p.prefix_digest.begin(), p.prefix_digest.end(), [](auto c) { return c; }))
        return fail(error, "checkpoint lacks its original sidecar receiver, bounded prefix and confirmed Flush sequence");
    Bytes b{'C','R','K','1'}; number(b, binding.size(), 2); b.insert(b.end(), binding.begin(), binding.end());
    number(b, p.ordinal); number(b, p.offset); number(b, p.flush_sequence); b.insert(b.end(), p.prefix_digest.begin(), p.prefix_digest.end());
    out.swap(b); return true;
}
struct ControlCleanupReceiveJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    FileReceiveBinding binding;
    Bytes encoded, preparation, digest_intent, digest_result, sidecar_intent, sidecar_result, sidecar_proof, terminal;
    std::shared_ptr<ControlCleanupFileJournal> sidecar;
    FileReceiveCallObservation original;
    bool attempted = false, prepared_ack = false, retained = false, retiring = false, digest_attempted = false, digest_ack = false, matches = false;
    bool sidecar_attempted = false, sidecar_ack = false;
    struct Checkpoint { FileReceiveCheckpoint observation; Bytes intent, result, native_proof; bool acknowledged = false; };
    std::vector<Checkpoint> checkpoints;
    std::atomic<bool> done{false};
    mutable std::mutex mutex;
    bool snapshot(ControlCleanupResource& out, bool& exists, std::string* error) {
        exists = false; if (journal->requires_reopen() && !journal->reconcile(error)) return false;
        const auto sessions = journal->sessions(); const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context; });
        if (s == sessions.end()) return fail(error, "original receive session context disappeared");
        const auto r = std::find_if(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == binding.resource; });
        if (r == s->resources.end()) return true;
        if (r->kind != ControlCleanupResourceKind::ClipboardStaging || r->prepared != preparation || r->disposition == ControlCleanupDisposition::Abandoned)
            return fail(error, "original receive preparation was replaced or abandoned");
        out = *r; exists = true; return true;
    }
    bool save_observation(uint64_t sequence, const Bytes& intent, const Bytes& result, bool& acknowledged, std::string* error) {
        if (acknowledged) return true;
        ControlCleanupResource r; bool exists; if (!snapshot(r, exists, error) || !exists) return false;
        if (r.effect_sequence + 1 == sequence && !r.effect_pending) {
            if (!journal->effect_intent(context.session_id, binding.resource, sequence, intent, error)) return false;
        } else if (r.effect_sequence != sequence || r.effect_intent != intent || r.effect_not_submitted)
            return fail(error, "receive confirmation conflicts with its original observation");
        if (!snapshot(r, exists, error) || !exists) return false;
        if (r.effect_pending) { if (!journal->effect_result(context.session_id, binding.resource, sequence, result, error)) return false; }
        else if (r.effect_result != result) return fail(error, "receive confirmation changed");
        acknowledged = true; return true;
    }
    bool save_sidecar(std::string* error) {
        return !sidecar_attempted || save_observation(1, sidecar_intent, sidecar_result, sidecar_ack, error);
    }
    bool save_digest(std::string* error) {
        return !digest_attempted || save_observation(unsigned(sidecar_attempted) + checkpoints.size() + 1, digest_intent, digest_result, digest_ack, error);
    }
    bool save_checkpoints(std::string* error) {
        for (size_t n = 0; n < checkpoints.size(); ++n) {
            auto& c = checkpoints[n]; if (!save_observation(unsigned(sidecar_attempted) + n + 1, c.intent, c.result, c.acknowledged, error)) return false;
        }
        return true;
    }
};
ControlCleanupReceiveJournal::ControlCleanupReceiveJournal(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
ControlCleanupReceiveJournal::~ControlCleanupReceiveJournal() = default;
std::shared_ptr<ControlCleanupReceiveJournal> ControlCleanupReceiveJournal::allocate(std::shared_ptr<ControlCleanupJournal> journal,
    const ControlCleanupContext& context, FileReceiveBinding binding, std::string* error) {
    Bytes encoded; if (!journal || !encode_file_receive_binding(binding, encoded, error)) return {};
    auto p = std::make_unique<Impl>(); p->journal = std::move(journal); p->context = context; p->binding = std::move(binding); p->encoded = std::move(encoded);
    p->preparation = {'C','R','P','1'}; p->preparation.insert(p->preparation.end(), p->encoded.begin(), p->encoded.end());
    if (p->binding.sidecar_required) p->preparation[3] = '2';
    return std::shared_ptr<ControlCleanupReceiveJournal>(new ControlCleanupReceiveJournal(std::move(p)));
}
bool ControlCleanupReceiveJournal::prepare(std::string* error) {
    std::lock_guard lock(impl_->mutex); if (impl_->attempted || impl_->retiring) return fail(error, "receive plan already prepared or retired");
    impl_->attempted = true; impl_->prepared_ack = impl_->journal->prepare_with_cleanup(impl_->context.session_id, impl_->binding.resource,
        ControlCleanupResourceKind::ClipboardStaging, impl_->preparation, 16, error); return impl_->prepared_ack;
}
bool ControlCleanupReceiveJournal::retain_original(FileReceiveCallObservation observation) {
    if (!observation.read || !observation.close_admission || !observation.retry) return false;
    const auto status = observation.status();
    std::lock_guard lock(impl_->mutex);
    if (!impl_->prepared_ack || impl_->retiring || impl_->retained || !status.observed || status.binding != impl_->binding || status.ordinary_closed) return false;
    impl_->original = std::move(observation); impl_->retained = true; return true;
}
bool ControlCleanupReceiveJournal::confirm_digest(uint64_t size, const std::array<uint8_t, 32>& digest, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->retained || impl_->retiring || impl_->done || (impl_->binding.sidecar_required && !impl_->sidecar_ack) ||
        (!impl_->checkpoints.empty() && !impl_->checkpoints.back().acknowledged)) return fail(error, "original receive digest admission is closed or its sidecar/checkpoint is unconfirmed");
    Bytes intent{'C','R','I','1'}; hash(intent, impl_->encoded); number(intent, size); intent.insert(intent.end(), digest.begin(), digest.end());
    if (impl_->digest_attempted && intent != impl_->digest_intent) return fail(error, "receive digest is not its original immutable observation");
    if (!impl_->digest_attempted) {
        impl_->digest_attempted = true; impl_->digest_intent = std::move(intent); impl_->matches = size == impl_->binding.offer.size && digest == impl_->binding.offer.digest;
        impl_->digest_result = {'C','R','R','1', static_cast<uint8_t>(impl_->matches)}; hash(impl_->digest_result, impl_->digest_intent);
    }
    return impl_->save_digest(error) && (impl_->matches || fail(error, "received bytes do not match the original offered digest/length"));
}
bool ControlCleanupReceiveJournal::publish_authorized() const {
    if (!write_authorized()) return false;
    FileReceiveCallObservation original; { std::lock_guard lock(impl_->mutex); original = impl_->original; }
    const auto status = original.status();
    std::lock_guard lock(impl_->mutex); return status.observed && !status.ordinary_closed && status.binding == impl_->binding &&
        impl_->retained && !impl_->retiring && impl_->digest_ack && impl_->matches && !impl_->done;
}
bool ControlCleanupReceiveJournal::confirm_sidecar(const std::shared_ptr<ControlCleanupFileJournal>& sidecar, std::string* error) {
    FileReceiveSidecarBinding binding; Bytes evidence;
    if (!sidecar || !sidecar->sidecar_evidence(binding, evidence)) return fail(error, "original sidecar Write/Flush results are unconfirmed");
    std::lock_guard lock(impl_->mutex);
    if (!impl_->binding.sidecar_required || binding.receive != impl_->binding || !impl_->retained || impl_->retiring || impl_->digest_attempted || impl_->done)
        return fail(error, "sidecar is not this original live receiver's metadata");
    Bytes intent{'C','R','S','1'}; hash(intent, impl_->encoded); hash(intent, evidence);
    if (impl_->sidecar_attempted && (impl_->sidecar != sidecar || impl_->sidecar_intent != intent)) return fail(error, "sidecar confirmation changed its original native object");
    if (!impl_->sidecar_attempted) { impl_->sidecar_attempted = true; impl_->sidecar = sidecar; impl_->sidecar_proof = evidence; impl_->sidecar_intent = std::move(intent);
        impl_->sidecar_result = {'C','R','A','1'}; hash(impl_->sidecar_result, impl_->sidecar_intent); }
    return impl_->save_sidecar(error);
}
bool ControlCleanupReceiveJournal::write_authorized() const {
    return data_authorized(false);
}
bool ControlCleanupReceiveJournal::flush_authorized() const {
    return data_authorized(true);
}
bool ControlCleanupReceiveJournal::data_authorized(bool checkpoint_flush) const {
    std::shared_ptr<ControlCleanupFileJournal> sidecar; Bytes proof; bool required;
    { std::lock_guard lock(impl_->mutex); required = impl_->binding.sidecar_required; sidecar = impl_->sidecar; proof = impl_->sidecar_proof; }
    FileReceiveSidecarBinding binding; Bytes actual;
    if (required && (!sidecar || !sidecar->sidecar_evidence(binding, actual) || actual != proof)) return false;
    FileReceiveCallObservation original; { std::lock_guard lock(impl_->mutex); original = impl_->original; }
    const auto status = original.status();
    std::lock_guard lock(impl_->mutex);
    if (!status.observed || status.ordinary_closed || status.binding != impl_->binding || !impl_->prepared_ack || !impl_->retained || impl_->retiring || impl_->done ||
        (required && (!impl_->sidecar_ack || binding.receive != impl_->binding || impl_->sidecar != sidecar))) return false;
    if (!status.checkpoint) return impl_->checkpoints.empty();
    if (!impl_->checkpoints.empty() && impl_->checkpoints.back().observation == *status.checkpoint) return impl_->checkpoints.back().acknowledged;
    const auto& c = *status.checkpoint;
    return checkpoint_flush && required && !c.flush_sequence && c.binding == impl_->binding && c.ordinal == impl_->checkpoints.size() + 1 &&
        c.ordinal <= kMaxReceiveCheckpoints && c.offset <= impl_->binding.offer.size &&
        (impl_->checkpoints.empty() || (impl_->checkpoints.back().acknowledged && c.offset > impl_->checkpoints.back().observation.offset));
}
bool ControlCleanupReceiveJournal::confirm_checkpoint(const FileReceiveCheckpoint& checkpoint,
    const std::shared_ptr<ControlCleanupFileJournal>& file, std::string* error) {
    Bytes encoded, proof;
    if (!encode_file_receive_checkpoint(checkpoint, encoded, error) || !file ||
        !belongs_to(impl_->journal, impl_->context, file->resource_id(), file->object_id()) || !file->checkpoint_evidence(checkpoint, proof))
        return fail(error, "checkpoint has no matching original payload Flush/identity proof");
    FileReceiveCallObservation original; { std::lock_guard lock(impl_->mutex); original = impl_->original; }
    const auto status = original.status();
    std::lock_guard lock(impl_->mutex);
    if (!impl_->retained || impl_->retiring || impl_->done || impl_->digest_attempted || !impl_->sidecar_ack || checkpoint.binding != impl_->binding ||
        !status.observed || status.ordinary_closed || status.binding != impl_->binding || status.checkpoint != checkpoint)
        return fail(error, "checkpoint is not this original live receiver's prefix observation");
    if (!impl_->checkpoints.empty() && impl_->checkpoints.back().observation == checkpoint) {
        if (impl_->checkpoints.back().native_proof != proof) return fail(error, "checkpoint changed its original native Flush proof");
        return impl_->save_checkpoints(error);
    }
    if (checkpoint.ordinal != impl_->checkpoints.size() + 1 || (!impl_->checkpoints.empty() &&
        (!impl_->checkpoints.back().acknowledged || checkpoint.offset <= impl_->checkpoints.back().observation.offset ||
         checkpoint.flush_sequence <= impl_->checkpoints.back().observation.flush_sequence)))
        return fail(error, "checkpoint cannot replace, regress or skip its original prefix sequence");
    Impl::Checkpoint c; c.observation = checkpoint; c.native_proof = proof; c.intent = {'C','C','I','1'};
    number(c.intent, encoded.size(), 2); c.intent.insert(c.intent.end(), encoded.begin(), encoded.end());
    number(c.intent, proof.size(), 2); c.intent.insert(c.intent.end(), proof.begin(), proof.end());
    hash(c.intent, impl_->checkpoints.empty() ? Bytes{} : impl_->checkpoints.back().result);
    c.result = {'C','C','R','1'}; hash(c.result, c.intent); impl_->checkpoints.push_back(std::move(c));
    return impl_->save_checkpoints(error);
}
bool ControlCleanupReceiveJournal::checkpoint_evidence(const FileReceiveCheckpoint& checkpoint, Bytes& evidence) const {
    evidence.clear(); std::lock_guard lock(impl_->mutex);
    if (!checkpoint.ordinal || checkpoint.ordinal > impl_->checkpoints.size()) return false;
    const auto& c = impl_->checkpoints[checkpoint.ordinal - 1];
    if (!c.acknowledged || c.observation != checkpoint) return false;
    evidence = {'C','C','P','1'}; number(evidence, c.intent.size(), 2); evidence.insert(evidence.end(), c.intent.begin(), c.intent.end());
    evidence.insert(evidence.end(), c.result.begin(), c.result.end()); return true;
}
bool ControlCleanupReceiveJournal::creation_authorized() const {
    FileReceiveCallObservation original; { std::lock_guard lock(impl_->mutex); original = impl_->original; }
    const auto status = original.status();
    std::lock_guard lock(impl_->mutex); return status.observed && !status.ordinary_closed && status.binding == impl_->binding &&
        impl_->prepared_ack && impl_->retained && !impl_->retiring && !impl_->done;
}
void ControlCleanupReceiveJournal::close_admission() {
    FileReceiveCallObservation original;
    { std::lock_guard lock(impl_->mutex); impl_->retiring = true; original = impl_->original; }
    if (original.close_admission) original.close_admission();
}
bool ControlCleanupReceiveJournal::retry_original() {
    FileReceiveCallObservation original; { std::lock_guard lock(impl_->mutex); if (!impl_->retiring) return false; original = impl_->original; }
    return !original.retry || original.retry();
}
bool ControlCleanupReceiveJournal::poll(std::string* error) {
    FileReceiveCallObservation original; bool retained;
    { std::lock_guard lock(impl_->mutex); if (impl_->done) return true; if (!impl_->retiring) return false; original = impl_->original; retained = impl_->retained; }
    const auto status = original.status();
    if (retained && (!status.complete() || status.binding != impl_->binding)) return fail(error, "original receiver calls/hash have not drained");
    std::lock_guard lock(impl_->mutex); if (impl_->done) return true;
    ControlCleanupResource r; bool exists;
    if (!impl_->snapshot(r, exists, error)) return false;
    if (!exists) { if (impl_->prepared_ack || retained) return fail(error, "original receive preparation disappeared"); impl_->done = true; return true; }
    if (!impl_->save_sidecar(error) || !impl_->save_checkpoints(error) || !impl_->save_digest(error) || !impl_->snapshot(r, exists, error) || !exists || r.effect_pending ||
        r.effect_sequence != unsigned(impl_->digest_attempted) + unsigned(impl_->sidecar_attempted) + impl_->checkpoints.size()) return false;
    if (impl_->terminal.empty()) { impl_->terminal = {'C','R','T','1'}; hash(impl_->terminal, impl_->encoded); number(impl_->terminal, retained, 1);
        number(impl_->terminal, impl_->digest_attempted, 1); hash(impl_->terminal, impl_->digest_attempted ? impl_->digest_intent : Bytes{});
        number(impl_->terminal, impl_->digest_ack, 1); number(impl_->terminal, impl_->matches, 1);
        if (impl_->binding.sidecar_required) { impl_->terminal[3] = '2'; number(impl_->terminal, impl_->sidecar_attempted, 1); number(impl_->terminal, impl_->sidecar_ack, 1); hash(impl_->terminal, impl_->sidecar_proof); }
        if (!impl_->checkpoints.empty() || status.checkpoint) {
            impl_->terminal[3] = '3'; number(impl_->terminal, impl_->checkpoints.size());
            hash(impl_->terminal, impl_->checkpoints.empty() ? Bytes{} : impl_->checkpoints.back().result);
            number(impl_->terminal, bool(status.checkpoint), 1);
            if (status.checkpoint) { const auto& c = *status.checkpoint; number(impl_->terminal, c.ordinal); number(impl_->terminal, c.offset);
                number(impl_->terminal, c.flush_sequence); impl_->terminal.insert(impl_->terminal.end(), c.prefix_digest.begin(), c.prefix_digest.end()); }
        }
        if (retained) { number(impl_->terminal, status.ordinary_closed, 1); number(impl_->terminal, status.calls_drained, 1); number(impl_->terminal, status.hash_released, 1); }
    }
    if (r.disposition == ControlCleanupDisposition::Verified) { if (r.retirement_evidence != impl_->terminal) return fail(error, "receive terminal proof changed"); }
    else {
        if (r.disposition == ControlCleanupDisposition::Open && !impl_->journal->retire(impl_->context.session_id, impl_->binding.resource, error)) return false;
        if (!impl_->journal->verify(impl_->context.session_id, impl_->binding.resource, impl_->terminal, error)) return false;
    }
    impl_->done = true; impl_->original = {}; impl_->sidecar.reset(); return true;
}
bool ControlCleanupReceiveJournal::verified() const { return impl_->done; }
const FileReceiveBinding& ControlCleanupReceiveJournal::binding() const { return impl_->binding; }
bool ControlCleanupReceiveJournal::belongs_to(const std::shared_ptr<ControlCleanupJournal>& journal, const ControlCleanupContext& context, uint64_t file, const std::string& object) const {
    return impl_->journal == journal && impl_->context == context && impl_->binding.file_resource == file && impl_->binding.file_object == object;
}
} // namespace chast
