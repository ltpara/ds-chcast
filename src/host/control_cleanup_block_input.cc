#include "chast/control_cleanup_block_input.h"
#include <algorithm>
#include <mutex>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
bool fail(std::string* error, const char* text) { if (error) *error = text; return false; }
void number(Bytes& b, uint64_t v, size_t width = 8) { for (size_t n = 0; n != width; ++n) b.push_back(static_cast<uint8_t>(v >> (8 * n))); }
void text(Bytes& b, const std::string& value) { number(b, value.size(), 2); b.insert(b.end(), value.begin(), value.end()); }
bool id_ok(const std::string& id) { return id.size() == 32 && std::all_of(id.begin(), id.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }); }
bool thread_ok(const BlockInputThreadContext& t) {
    const auto named = [](const auto& s) { return !s.empty() && s.size() <= 1024 && s.find('\0') == std::string::npos; };
    return t.thread_id && t.thread_created && named(t.window_station) && named(t.desktop);
}
void thread(Bytes& b, const BlockInputThreadContext& t) { number(b, t.thread_id, 4); number(b, t.thread_created); text(b, t.window_station); text(b, t.desktop); }
Bytes proof(const std::string& id, uint64_t sequence) { Bytes b{'C', 'B', 'P', '2'}; b.insert(b.end(), id.begin(), id.end()); number(b, sequence); return b; }
}
bool encode_control_cleanup_block_input_intent(const BlockInputIntent& i, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!id_ok(i.object_id) || !thread_ok(i.thread) || !i.sequence || (i.cleanup && i.block))
        return fail(error, "invalid original input-block intent identity/purpose");
    Bytes b{'C', 'B', 'I', '1'}; b.insert(b.end(), i.object_id.begin(), i.object_id.end()); thread(b, i.thread);
    number(b, i.sequence); number(b, i.block, 1); number(b, i.cleanup, 1); out.swap(b); return true;
}
bool encode_control_cleanup_block_input_result(const BlockInputResult& r, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!r.sequence || r.succeeded != (r.return_value != 0) || (r.succeeded && r.last_error))
        return fail(error, "invalid original BlockInput BOOL/error result");
    Bytes b{'C', 'B', 'R', '1'}; number(b, r.sequence); number(b, r.return_value, 4); number(b, r.last_error, 4); number(b, r.succeeded, 1);
    out.swap(b); return true;
}
struct ControlCleanupBlockInputJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    uint64_t resource = 0, sequence = 0;
    std::string object;
    BlockInputThreadContext thread_context;
    BlockInputIntent intent;
    Bytes preparation, intent_data, result_data;
    bool bound = false, preparation_attempted = false, preparation_ack = false;
    bool pending = false, authorized = false, active = false, failed = false, fatal = false, retiring = false, verified = false;
    mutable std::mutex mutex;
    bool snapshot(ControlCleanupResource& r, bool& exists, std::string* error) {
        exists = false;
        if (journal->requires_reopen() && !journal->reconcile(error)) return false;
        const auto sessions = journal->sessions();
        const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context; });
        if (s == sessions.end()) return fail(error, "original input-block session disappeared");
        const auto found = std::find_if(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; });
        if (found == s->resources.end()) return true;
        if (found->kind != ControlCleanupResourceKind::BlockInput || found->prepared != preparation)
            return fail(error, "input-block object preparation conflicts with durable history");
        r = *found; exists = true; return true;
    }
    bool retire(std::string* error) {
        ControlCleanupResource r; bool exists;
        if (!snapshot(r, exists, error)) return false;
        if (!exists) {
            if (preparation_ack || sequence) return fail(error, "input-block original preparation disappeared");
            retiring = true; if (!bound) verified = true; return true;
        }
        if (r.disposition == ControlCleanupDisposition::Abandoned) return fail(error, "abandoned input-block object cannot be verified");
        if (r.disposition == ControlCleanupDisposition::Open && !journal->retire(context.session_id, resource, error)) return false;
        retiring = true; return true;
    }
    bool valid_next(const BlockInputIntent& i, Bytes& data, std::string* error) const {
        return bound && preparation_ack && i.object_id == object && i.thread == thread_context && !pending &&
            i.sequence == sequence + 1 && encode_control_cleanup_block_input_intent(i, data, error) && i.block != active;
    }
};
ControlCleanupBlockInputJournal::ControlCleanupBlockInputJournal(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
ControlCleanupBlockInputJournal::~ControlCleanupBlockInputJournal() = default;
std::shared_ptr<ControlCleanupBlockInputJournal> ControlCleanupBlockInputJournal::allocate(std::shared_ptr<ControlCleanupJournal> journal,
    const ControlCleanupContext& context, uint64_t resource, std::string* error) {
    if (error) error->clear();
    if (!journal || !resource) { fail(error, "input-block object requires an original admitted resource"); return {}; }
    const auto sessions = journal->sessions();
    const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context && !s.ended; });
    if (s == sessions.end() || std::any_of(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; }) ||
        std::none_of(s->resources.begin(), s->resources.end(), [](const auto& r) {
            return r.id == 18 && r.kind == ControlCleanupResourceKind::BlockInput && r.disposition == ControlCleanupDisposition::Open &&
                r.effect_sequence == 1 && r.effect_pending && r.effect_intent == Bytes({'C', 'S', 'I', '1', 2});
        })) { fail(error, "input-block object has no active original application scope"); return {}; }
    auto p = std::make_unique<Impl>(); p->journal = std::move(journal); p->context = context; p->resource = resource; p->object = generate_control_cleanup_id();
    if (!id_ok(p->object)) { fail(error, "cannot generate an input-block object nonce"); return {}; }
    return std::shared_ptr<ControlCleanupBlockInputJournal>(new ControlCleanupBlockInputJournal(std::move(p)));
}
BlockInputObserver ControlCleanupBlockInputJournal::observer() {
    auto self = shared_from_this();
    return {impl_->object, {}, [self](const auto& t) { return self->prepare_owner(t); },
        [self](const auto& i) { return self->prepare(i); }, [self](const auto& i) { return self->not_submitted(i); },
        [self](const auto& r) { return self->complete(r); }, [self](uint64_t n) { return self->recover_cleanup(n); }};
}
bool ControlCleanupBlockInputJournal::bind_original() {
    std::lock_guard lock(impl_->mutex);
    if (impl_->bound || impl_->retiring || impl_->verified) return false;
    impl_->bound = true; return true;
}
bool ControlCleanupBlockInputJournal::prepare_owner(const BlockInputThreadContext& t) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->bound || impl_->retiring || impl_->preparation_attempted || !thread_ok(t)) return false;
    BlockInputThreadContext actual_thread; auto actual_process = impl_->context; std::string identity_error;
    if (!capture_block_input_thread(actual_thread, &identity_error) || actual_thread != t ||
        !capture_control_cleanup_process(actual_process, &identity_error) ||
        actual_process.store.owner_sid != impl_->context.store.owner_sid || actual_process.os_session_id != impl_->context.os_session_id ||
        actual_process.process_id != impl_->context.process_id || actual_process.process_created != impl_->context.process_created) return false;
    impl_->preparation_attempted = true; impl_->thread_context = t;
    impl_->preparation = {'C', 'B', 'L', '1'}; number(impl_->preparation, 18);
    impl_->preparation.insert(impl_->preparation.end(), impl_->object.begin(), impl_->object.end()); thread(impl_->preparation, t);
    std::string error;
    impl_->preparation_ack = impl_->journal->prepare_with_cleanup(impl_->context.session_id, impl_->resource,
        ControlCleanupResourceKind::BlockInput, impl_->preparation, 64, &error);
    return impl_->preparation_ack;
}
bool ControlCleanupBlockInputJournal::prepare(const BlockInputIntent& i) {
    std::lock_guard lock(impl_->mutex); Bytes data; std::string error;
    if (impl_->failed || impl_->fatal || impl_->verified) return false;
    if (!impl_->valid_next(i, data, &error)) { impl_->fatal = true; return false; }
    impl_->intent = i; impl_->intent_data = std::move(data); impl_->result_data.clear();
    impl_->sequence = i.sequence; impl_->pending = true; impl_->authorized = false;
    if (impl_->retiring && !i.cleanup) { impl_->failed = true; return false; }
    if (i.cleanup && !impl_->retiring) { impl_->fatal = true; return false; }
    const bool saved = i.cleanup ? impl_->journal->cleanup_intent(impl_->context.session_id, impl_->resource, i.sequence, impl_->intent_data, &error)
        : impl_->journal->effect_intent(impl_->context.session_id, impl_->resource, i.sequence, impl_->intent_data, &error);
    if (!saved) { impl_->failed = true; return false; } impl_->authorized = true; return true;
}
bool ControlCleanupBlockInputJournal::not_submitted(const BlockInputIntent& i) {
    std::lock_guard lock(impl_->mutex); Bytes data; std::string error;
    if (impl_->fatal || impl_->verified || !impl_->bound || i.object_id != impl_->object || i.thread != impl_->thread_context ||
        !encode_control_cleanup_block_input_intent(i, data, &error)) return false;
    if (i.sequence == impl_->sequence) {
        if (data != impl_->intent_data || !impl_->result_data.empty() || (!impl_->pending && impl_->authorized)) { impl_->fatal = true; return false; }
    } else {
        if (impl_->failed || !impl_->valid_next(i, data, &error)) { impl_->fatal = true; return false; }
        impl_->intent = i; impl_->intent_data = std::move(data); impl_->result_data.clear(); impl_->sequence = i.sequence; impl_->pending = true;
    }
    impl_->authorized = false; impl_->failed = true; return true;
}
bool ControlCleanupBlockInputJournal::complete(const BlockInputResult& r) {
    std::lock_guard lock(impl_->mutex); Bytes data; std::string error;
    if (impl_->failed || impl_->fatal || impl_->verified) return false;
    if (r.sequence != impl_->sequence || !encode_control_cleanup_block_input_result(r, data, &error)) { impl_->fatal = true; return false; }
    if (!impl_->pending) {
        if (data != impl_->result_data) { impl_->fatal = true; return false; }
        ControlCleanupResource recorded; bool exists;
        return impl_->snapshot(recorded, exists, &error) && exists && !recorded.effect_pending && !recorded.effect_not_submitted &&
            recorded.effect_sequence == r.sequence && recorded.effect_intent == impl_->intent_data && recorded.effect_result == data;
    }
    if (!impl_->authorized || (!impl_->result_data.empty() && impl_->result_data != data)) { impl_->fatal = true; return false; }
    impl_->result_data = std::move(data); if (r.succeeded) impl_->active = impl_->intent.block;
    if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, r.sequence, impl_->result_data, &error)) { impl_->failed = true; return false; }
    impl_->pending = false; return true;
}
bool ControlCleanupBlockInputJournal::begin_retirement(std::string* error) { std::lock_guard lock(impl_->mutex); return impl_->retire(error); }
bool ControlCleanupBlockInputJournal::recover_cleanup(uint64_t sequence) {
    std::lock_guard lock(impl_->mutex); std::string error;
    if (impl_->fatal || sequence != impl_->sequence || !impl_->retire(&error)) return false;
    ControlCleanupResource r; bool exists;
    if (!impl_->snapshot(r, exists, &error)) return false;
    if (!exists) return impl_->retiring && !impl_->preparation_ack && sequence == 0;
    const auto conflict = [&] { impl_->fatal = true; return false; };
    if (!sequence) { if (r.effect_sequence || r.effect_pending) return conflict(); }
    else if (!impl_->authorized) {
        if (r.effect_sequence == sequence && !r.effect_pending) {
            if (!r.effect_not_submitted || r.effect_intent != impl_->intent_data) return conflict();
        } else {
            if (r.effect_pending ? (r.effect_sequence != sequence || r.effect_intent != impl_->intent_data) : r.effect_sequence + 1 != sequence) return conflict();
            if (!impl_->journal->effect_not_submitted(impl_->context.session_id, impl_->resource, sequence, impl_->intent_data, &error)) return false;
        }
    } else {
        if (impl_->result_data.empty()) return false;
        if (r.effect_sequence != sequence || r.effect_intent != impl_->intent_data || r.effect_not_submitted) return conflict();
        if (r.effect_pending) { if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, sequence, impl_->result_data, &error)) return false; }
        else if (r.effect_result != impl_->result_data) return conflict();
    }
    impl_->pending = impl_->failed = false; return true;
}
bool ControlCleanupBlockInputJournal::complete_retirement(const BlockInputCleanupStatus& s, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->retiring || !impl_->bound || !s.complete() || s.object_id != impl_->object || s.api_sequence != impl_->sequence ||
        impl_->pending || impl_->failed || impl_->fatal || impl_->active || (impl_->preparation_attempted && s.thread != impl_->thread_context))
        return fail(error, "original input-block thread/object has not proved release and join");
    ControlCleanupResource r; bool exists;
    if (!impl_->snapshot(r, exists, error)) return false;
    if (!exists) { if (impl_->preparation_ack || impl_->sequence) return false; impl_->verified = true; return true; }
    if (r.effect_pending || r.effect_sequence != impl_->sequence) return false;
    const auto evidence = proof(impl_->object, impl_->sequence);
    if (r.disposition == ControlCleanupDisposition::Verified) {
        if (r.retirement_evidence != evidence) return fail(error, "input-block terminal proof conflicts with original object");
    } else if (!impl_->journal->verify(impl_->context.session_id, impl_->resource, evidence, error)) return false;
    impl_->verified = true; return true;
}
bool ControlCleanupBlockInputJournal::retire_unused(std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->bound || impl_->sequence || impl_->preparation_attempted) return fail(error, "bound input-block owner cannot claim unused factory");
    return impl_->retire(error);
}
bool ControlCleanupBlockInputJournal::verified() const { std::lock_guard lock(impl_->mutex); return impl_->verified; }
const std::string& ControlCleanupBlockInputJournal::object_id() const { return impl_->object; }
}
