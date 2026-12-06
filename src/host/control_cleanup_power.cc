#define NOMINMAX
#include "chast/control_cleanup_power.h"
#include <windows.h>
#include <algorithm>
#include <mutex>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
bool fail(std::string* error, const char* text) { if (error) *error = text; return false; }
void number(Bytes& b, uint64_t value, size_t width = 8) {
    for (size_t i = 0; i != width; ++i) b.push_back(static_cast<uint8_t>(value >> (8 * i)));
}
bool id_ok(const std::string& id) {
    return id.size() == 32 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
std::string reason(const std::string& id) { return "chast: an authenticated remote session is active [" + id + "]"; }
bool valid_handle(uint64_t value) { return value && value != UINT64_MAX && value != UINT32_MAX; }
bool known_api(PowerRequestApi api) { return api >= PowerRequestApi::Create && api <= PowerRequestApi::Close; }
Bytes proof(const std::string& object, uint64_t sequence, bool never_created) {
    Bytes b{'C', 'P', 'P', '2'}; b.insert(b.end(), object.begin(), object.end());
    number(b, sequence); number(b, never_created, 1); return b;
}
}

bool encode_control_cleanup_power_intent(const PowerRequestIntent& i, Bytes& data, std::string* error) {
    if (error) error->clear(); data.clear();
    if (!id_ok(i.object_id) || !i.sequence || !known_api(i.api)) return fail(error, "power object/API identity is invalid");
    const bool create = i.api == PowerRequestApi::Create, close = i.api == PowerRequestApi::Close;
    if (i.cleanup != (i.api == PowerRequestApi::Clear || close) ||
        ((create || close) ? i.requirement != PowerRequestRequirement::None :
            (i.requirement != PowerRequestRequirement::System && i.requirement != PowerRequestRequirement::Display)) ||
        (create ? (i.handle_value != 0 || i.context_version != POWER_REQUEST_CONTEXT_VERSION ||
            i.context_flags != POWER_REQUEST_CONTEXT_SIMPLE_STRING || i.reason != reason(i.object_id)) :
            (!valid_handle(i.handle_value) || i.context_version || i.context_flags || !i.reason.empty())))
        return fail(error, "power intent does not describe the exact create/set/cleanup boundary");
    Bytes b{'C', 'P', 'I', '1'}; b.insert(b.end(), i.object_id.begin(), i.object_id.end());
    number(b, i.sequence); number(b, static_cast<uint8_t>(i.api), 1); number(b, static_cast<uint8_t>(i.requirement), 1);
    number(b, i.handle_value); number(b, i.context_version, 4); number(b, i.context_flags, 4);
    number(b, i.cleanup, 1); number(b, i.reason.size(), 2); b.insert(b.end(), i.reason.begin(), i.reason.end());
    data.swap(b); return true;
}
bool encode_control_cleanup_power_result(const PowerRequestResult& r, Bytes& data, std::string* error) {
    if (error) error->clear(); data.clear();
    if (!r.sequence || !known_api(r.api) ||
        (r.api == PowerRequestApi::Create ? (!r.return_value || r.succeeded != valid_handle(r.return_value)) :
            (r.return_value > UINT32_MAX || r.succeeded != (r.return_value != 0))) || (r.succeeded && r.last_error))
        return fail(error, "power result does not contain a valid original API return");
    Bytes b{'C', 'P', 'R', '1'}; number(b, r.sequence); number(b, static_cast<uint8_t>(r.api), 1);
    number(b, r.return_value); number(b, r.last_error, 4); number(b, r.succeeded, 1);
    data.swap(b); return true;
}

struct ControlCleanupPowerJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    uint64_t resource = 0, sequence = 0, handle = 0;
    std::string object;
    Bytes preparation, intent_data, result_data;
    PowerRequestIntent intent;
    bool keep_display = false, bound = false, preparation_ack = false;
    bool pending = false, authorized = false, failed = false, fatal = false, retiring = false, verified = false;
    bool ever_created = false, system = false, display = false;
    mutable std::mutex mutex;

    bool valid_next_intent(const PowerRequestIntent& i, Bytes& data, std::string* error) const {
        return bound && i.object_id == object && !pending && i.sequence == sequence + 1 &&
            encode_control_cleanup_power_intent(i, data, error) &&
            (i.api == PowerRequestApi::Create ? sequence == 0 : i.handle_value == handle) &&
            (i.api != PowerRequestApi::Set || (i.requirement == PowerRequestRequirement::Display ?
                (keep_display && !display && system) : !system)) &&
            (i.api != PowerRequestApi::Clear || (i.requirement == PowerRequestRequirement::Display ? display : system)) &&
            (i.api != PowerRequestApi::Close || (!system && !display));
    }

    bool snapshot(ControlCleanupResource& out, bool& exists, std::string* error) {
        if (error) error->clear(); exists = false;
        if (journal->requires_reopen() && !journal->reconcile(error)) return false;
        const auto sessions = journal->sessions();
        const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context; });
        if (s == sessions.end()) return fail(error, "power original session context disappeared");
        const auto r = std::find_if(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; });
        if (r == s->resources.end()) return true;
        if (r->kind != ControlCleanupResourceKind::Power || r->prepared != preparation)
            return fail(error, "power object preparation conflicts with durable history");
        out = *r; exists = true; return true;
    }
    bool retire(std::string* error) {
        ControlCleanupResource r; bool exists = false;
        if (!snapshot(r, exists, error)) return false;
        if (!exists) {
            if (bound || sequence || preparation_ack) return fail(error, "power object lost a published preparation");
            retiring = verified = true; return true; // no factory or API was authorized
        }
        if (r.disposition == ControlCleanupDisposition::Abandoned) return fail(error, "abandoned power object cannot be verified");
        if (r.disposition == ControlCleanupDisposition::Open && !journal->retire(context.session_id, resource, error)) return false;
        retiring = true; return true;
    }
};
ControlCleanupPowerJournal::ControlCleanupPowerJournal(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ControlCleanupPowerJournal::~ControlCleanupPowerJournal() = default;
std::shared_ptr<ControlCleanupPowerJournal> ControlCleanupPowerJournal::allocate(std::shared_ptr<ControlCleanupJournal> journal,
    const ControlCleanupContext& context, uint64_t resource, bool keep_display_on, std::string* error) {
    if (error) error->clear();
    if (!journal || !resource) { fail(error, "power journal requires an original admitted store/resource"); return {}; }
    const auto sessions = journal->sessions();
    const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context && !s.ended; });
    const auto parent = 16 + static_cast<uint8_t>(ControlCleanupResourceKind::Power);
    if (s == sessions.end() || std::any_of(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; }) ||
        std::none_of(s->resources.begin(), s->resources.end(), [&](const auto& r) {
            return r.id == parent && r.kind == ControlCleanupResourceKind::Power && r.disposition == ControlCleanupDisposition::Open &&
                r.effect_pending && r.effect_sequence == 1 && r.effect_intent == Bytes({'C', 'S', 'I', '1', static_cast<uint8_t>(ControlCleanupResourceKind::Power)});
        })) {
        fail(error, "power resource does not match a new original session resource"); return {};
    }
    auto state = std::make_unique<Impl>(); state->journal = std::move(journal); state->context = context;
    state->resource = resource; state->keep_display = keep_display_on; state->object = generate_control_cleanup_id();
    if (!id_ok(state->object)) { fail(error, "cannot generate a power object nonce"); return {}; }
    state->preparation = {'C', 'P', 'L', '1'};
    number(state->preparation, 16 + static_cast<uint8_t>(ControlCleanupResourceKind::Power)); // original scope parent
    state->preparation.insert(state->preparation.end(), state->object.begin(), state->object.end());
    number(state->preparation, keep_display_on, 1);
    number(state->preparation, sizeof(void*), 1);
    return std::shared_ptr<ControlCleanupPowerJournal>(new ControlCleanupPowerJournal(std::move(state)));
}
bool ControlCleanupPowerJournal::publish_preparation(std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->preparation_ack || impl_->retiring) return fail(error, "power preparation was already attempted or retired");
    impl_->preparation_ack = impl_->journal->prepare_with_cleanup(impl_->context.session_id, impl_->resource,
        ControlCleanupResourceKind::Power, impl_->preparation, 64, error);
    return impl_->preparation_ack;
}
PowerRequestObserver ControlCleanupPowerJournal::observer() {
    auto self = shared_from_this();
    return {impl_->object, [self](const auto& i) { return self->prepare(i); },
        [self](const auto& r) { return self->complete(r); }, [self](uint64_t seq) { return self->recover_cleanup(seq); }, {},
        [self](const auto& i) { return self->not_submitted(i); }};
}
bool ControlCleanupPowerJournal::bind_original() {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->preparation_ack || impl_->bound || impl_->retiring || impl_->verified) return false;
    impl_->bound = true; return true;
}
bool ControlCleanupPowerJournal::prepare(const PowerRequestIntent& i) {
    std::lock_guard lock(impl_->mutex); Bytes data; std::string error;
    if (impl_->failed || impl_->fatal || impl_->verified) return false;
    if (!impl_->valid_next_intent(i, data, &error)) { impl_->fatal = true; return false; }
    impl_->intent = i; impl_->intent_data = std::move(data); impl_->result_data.clear();
    impl_->sequence = i.sequence; impl_->pending = true; impl_->authorized = false;
    if (impl_->retiring && !i.cleanup) { impl_->failed = true; return false; }
    if (i.cleanup && !impl_->retiring) { impl_->fatal = true; return false; }
    const bool saved = i.cleanup ? impl_->journal->cleanup_intent(impl_->context.session_id, impl_->resource, i.sequence, impl_->intent_data, &error) :
        impl_->journal->effect_intent(impl_->context.session_id, impl_->resource, i.sequence, impl_->intent_data, &error);
    if (!saved) { impl_->failed = true; return false; }
    impl_->authorized = true; return true;
}
bool ControlCleanupPowerJournal::not_submitted(const PowerRequestIntent& i) {
    std::lock_guard lock(impl_->mutex); Bytes data; std::string error;
    if (impl_->fatal || impl_->verified || !impl_->bound || i.object_id != impl_->object ||
        !encode_control_cleanup_power_intent(i, data, &error)) return false;
    if (i.sequence == impl_->sequence) {
        if (data != impl_->intent_data || !impl_->result_data.empty() || (!impl_->pending && impl_->authorized)) {
            impl_->fatal = true; return false;
        }
    } else {
        // A callback can fail before it even invokes this journal adapter.
        // Cache the original backend's exact veto without authorizing an API.
        if (impl_->failed || !impl_->valid_next_intent(i, data, &error)) { impl_->fatal = true; return false; }
        impl_->intent = i; impl_->intent_data = std::move(data); impl_->result_data.clear(); impl_->sequence = i.sequence; impl_->pending = true;
    }
    impl_->authorized = false; impl_->failed = true;
    return true;
}
bool ControlCleanupPowerJournal::complete(const PowerRequestResult& r) {
    std::lock_guard lock(impl_->mutex); Bytes data; std::string error;
    if (impl_->failed || impl_->fatal || impl_->verified) return false;
    if (!impl_->pending) {
        if (r.sequence != impl_->sequence || r.api != impl_->intent.api || !encode_control_cleanup_power_result(r, data, &error) ||
            data != impl_->result_data) { impl_->fatal = true; return false; }
        ControlCleanupResource recorded; bool exists = false;
        return impl_->snapshot(recorded, exists, &error) && exists && !recorded.effect_pending && !recorded.effect_not_submitted &&
            recorded.effect_sequence == r.sequence && recorded.effect_intent == impl_->intent_data && recorded.effect_result == data;
    }
    if (!impl_->pending || !impl_->authorized || r.sequence != impl_->sequence || r.api != impl_->intent.api ||
        !encode_control_cleanup_power_result(r, data, &error)) { impl_->fatal = true; return false; }
    impl_->result_data = std::move(data);
    if (r.succeeded) {
        if (r.api == PowerRequestApi::Create) { impl_->ever_created = true; impl_->handle = r.return_value; }
        if (r.api == PowerRequestApi::Set) (impl_->intent.requirement == PowerRequestRequirement::Display ? impl_->display : impl_->system) = true;
        if (r.api == PowerRequestApi::Clear) (impl_->intent.requirement == PowerRequestRequirement::Display ? impl_->display : impl_->system) = false;
        if (r.api == PowerRequestApi::Close) impl_->handle = 0;
    }
    if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, r.sequence, impl_->result_data, &error)) {
        impl_->failed = true; return false;
    }
    impl_->pending = false; return true;
}
bool ControlCleanupPowerJournal::begin_retirement(std::string* error) { std::lock_guard lock(impl_->mutex); return impl_->retire(error); }
bool ControlCleanupPowerJournal::recover_cleanup(uint64_t sequence) {
    std::lock_guard lock(impl_->mutex); std::string error;
    if (impl_->fatal || sequence != impl_->sequence || !impl_->retire(&error)) return false;
    ControlCleanupResource r; bool exists = false;
    if (!impl_->snapshot(r, exists, &error) || !exists) return false;
    const auto conflict = [&] { impl_->fatal = true; return false; };
    if (!sequence) { if (r.effect_sequence || r.effect_pending) return conflict(); }
    else if (!impl_->authorized) {
        if (r.effect_sequence == sequence && !r.effect_pending) {
            if (!r.effect_not_submitted || r.effect_intent != impl_->intent_data) return conflict();
        } else {
            if (r.effect_pending ? (r.effect_sequence != sequence || r.effect_intent != impl_->intent_data) :
                r.effect_sequence + 1 != sequence) return conflict();
            if (!impl_->journal->effect_not_submitted(impl_->context.session_id, impl_->resource, sequence, impl_->intent_data, &error)) return false;
        }
    } else {
        if (impl_->result_data.empty()) return false; // actual backend did not return
        if (r.effect_sequence != sequence || r.effect_intent != impl_->intent_data || r.effect_not_submitted) return conflict();
        if (r.effect_pending) {
            if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, sequence, impl_->result_data, &error)) return false;
        } else if (r.effect_result != impl_->result_data) return conflict();
    }
    impl_->pending = impl_->failed = false; return true;
}
bool ControlCleanupPowerJournal::complete_retirement(const PowerCleanupStatus& status, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->retiring || !impl_->bound || !status.complete() || status.object_id != impl_->object ||
        status.api_sequence != impl_->sequence || impl_->pending || impl_->failed || impl_->fatal || impl_->handle || impl_->system || impl_->display)
        return fail(error, "original power object has not proved its exact outcomes and closed handle");
    ControlCleanupResource r; bool exists = false;
    if (!impl_->snapshot(r, exists, error) || !exists || r.effect_pending || r.effect_sequence != impl_->sequence) return false;
    const auto data = proof(impl_->object, impl_->sequence, !impl_->ever_created);
    if (r.disposition == ControlCleanupDisposition::Verified) {
        if (r.retirement_evidence != data) return fail(error, "power terminal proof belongs to a different outcome");
    } else if (!impl_->journal->verify(impl_->context.session_id, impl_->resource, data, error)) return false;
    impl_->verified = true; return true;
}
bool ControlCleanupPowerJournal::retire_unused(std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->bound || impl_->sequence || impl_->pending || impl_->fatal) return fail(error, "a bound power backend cannot claim its factory was unused");
    if (!impl_->retire(error)) return false;
    if (impl_->verified) return true;
    ControlCleanupResource r; bool exists = false;
    if (!impl_->snapshot(r, exists, error) || !exists) return false;
    const auto data = proof(impl_->object, 0, true);
    if (r.disposition == ControlCleanupDisposition::Verified) {
        if (r.retirement_evidence != data) return fail(error, "unused power terminal proof conflicts with its original owner");
    } else if (!impl_->journal->verify(impl_->context.session_id, impl_->resource, data, error)) return false;
    impl_->verified = true; return true;
}
bool ControlCleanupPowerJournal::verified() const { std::lock_guard lock(impl_->mutex); return impl_->verified; }
const std::string& ControlCleanupPowerJournal::object_id() const { return impl_->object; }
uint64_t ControlCleanupPowerJournal::resource_id() const { return impl_->resource; }
}
