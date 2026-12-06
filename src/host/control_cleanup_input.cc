#define NOMINMAX
#include "chast/control_cleanup_input.h"
#include <algorithm>
#include <mutex>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
bool fail(std::string* error, const char* message) { if (error) *error = message; return false; }
void n(Bytes& b, uint64_t value, size_t width = 4) {
    for (size_t i = 0; i != width; ++i) b.push_back(static_cast<uint8_t>(value >> (8 * i)));
}
void point(Bytes& b, POINT p) { n(b, static_cast<uint32_t>(p.x)); n(b, static_cast<uint32_t>(p.y)); }
void rect(Bytes& b, RECT r) {
    n(b, static_cast<uint32_t>(r.left)); n(b, static_cast<uint32_t>(r.top));
    n(b, static_cast<uint32_t>(r.right)); n(b, static_cast<uint32_t>(r.bottom));
}
void pointer(Bytes& b, const POINTER_INFO& p) {
    n(b, p.pointerType); n(b, p.pointerId); n(b, p.frameId); n(b, p.pointerFlags);
    n(b, reinterpret_cast<uintptr_t>(p.sourceDevice), 8); n(b, reinterpret_cast<uintptr_t>(p.hwndTarget), 8);
    point(b, p.ptPixelLocation); point(b, p.ptHimetricLocation);
    point(b, p.ptPixelLocationRaw); point(b, p.ptHimetricLocationRaw);
    n(b, p.dwTime); n(b, p.historyCount); n(b, static_cast<uint32_t>(p.InputData));
    n(b, p.dwKeyStates); n(b, p.PerformanceCount, 8); n(b, p.ButtonChangeType);
}
void touch(Bytes& b, const POINTER_TOUCH_INFO& p) {
    pointer(b, p.pointerInfo); n(b, p.touchFlags); n(b, p.touchMask);
    rect(b, p.rcContact); rect(b, p.rcContactRaw); n(b, p.orientation); n(b, p.pressure);
}
void pen(Bytes& b, const POINTER_PEN_INFO& p) {
    pointer(b, p.pointerInfo); n(b, p.penFlags); n(b, p.penMask); n(b, p.pressure);
    n(b, p.rotation); n(b, static_cast<uint32_t>(p.tiltX)); n(b, static_cast<uint32_t>(p.tiltY));
}
bool known_api(InputSideEffectApi api) {
    return api >= InputSideEffectApi::SendInput && api <= InputSideEffectApi::InjectSyntheticPointerInput;
}
bool release_payload(const InputSideEffectIntent& i) {
    if (i.api == InputSideEffectApi::SendInput) {
        for (const auto& p : i.inputs) {
            if (p.type == INPUT_KEYBOARD) {
                if (!(p.ki.dwFlags & KEYEVENTF_KEYUP)) return false;
            } else if (p.type == INPUT_MOUSE) {
                constexpr DWORD ups = MOUSEEVENTF_LEFTUP | MOUSEEVENTF_RIGHTUP | MOUSEEVENTF_MIDDLEUP | MOUSEEVENTF_XUP;
                if (!p.mi.dwFlags || (p.mi.dwFlags & ~ups)) return false;
            } else return false;
        }
    } else if (i.api == InputSideEffectApi::InjectTouchInput) {
        for (const auto& p : i.touch_contacts) if (p.pointerInfo.pointerFlags & POINTER_FLAG_DOWN) return false;
    } else {
        for (const auto& p : i.pointer_inputs) {
            const auto flags = p.type == PT_PEN ? p.penInfo.pointerInfo.pointerFlags : p.touchInfo.pointerInfo.pointerFlags;
            if (flags & POINTER_FLAG_DOWN) return false;
        }
    }
    return true;
}
Bytes cleanup_proof(const InputCleanupStatus& s) {
    Bytes b{'C', 'I', 'C', '1'};
    n(b, s.thread_joined, 1); n(b, s.effects_known, 1); n(b, s.held_keys, 8);
    n(b, s.held_buttons, 2); n(b, s.touch_contacts, 8); n(b, s.pen_down, 1); n(b, s.fallback_pointer, 1);
    n(b, s.abandoned_desktop_states, 8); n(b, s.recovered_desktop_states, 8);
    n(b, s.release_attempts, 8); n(b, s.failed_release_attempts, 8); return b;
}
} // namespace
bool encode_control_cleanup_input_intent(const InputSideEffectIntent& i, Bytes& payload, std::string* error) {
    if (error) error->clear(); payload.clear();
    if (!known_api(i.api) || !i.sequence || i.input_desktop_name.empty() || i.input_desktop_name.size() > 256 ||
        i.input_desktop_name.find('\0') != std::string::npos ||
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, i.input_desktop_name.data(),
            static_cast<int>(i.input_desktop_name.size()), nullptr, 0) <= 0)
        return fail(error, "input intent API, sequence or exact desktop name is invalid");
    if (i.cleanup && !release_payload(i)) return fail(error, "cleanup input must not introduce a new press or movement");
    Bytes b{'C', 'I', 'I', '2'}; n(b, static_cast<uint8_t>(i.api), 1); n(b, i.sequence, 8);
    n(b, i.cleanup, 1); n(b, i.cleanup_records_required, 8);
    n(b, i.input_desktop_name.size(), 2); b.insert(b.end(), i.input_desktop_name.begin(), i.input_desktop_name.end());
    switch (i.api) {
    case InputSideEffectApi::SendInput:
        if (i.inputs.empty() || i.inputs.size() > 256 || !i.touch_contacts.empty() || !i.pointer_inputs.empty())
            return fail(error, "input intent has an empty, excessive or mixed SendInput batch");
        n(b, i.inputs.size(), 2);
        for (const auto& input : i.inputs) {
            n(b, input.type);
            switch (input.type) {
            case INPUT_KEYBOARD:
                n(b, input.ki.wVk, 2); n(b, input.ki.wScan, 2); n(b, input.ki.dwFlags);
                n(b, input.ki.time); n(b, input.ki.dwExtraInfo, 8); break;
            case INPUT_MOUSE:
                n(b, static_cast<uint32_t>(input.mi.dx)); n(b, static_cast<uint32_t>(input.mi.dy));
                n(b, input.mi.mouseData); n(b, input.mi.dwFlags); n(b, input.mi.time); n(b, input.mi.dwExtraInfo, 8); break;
            case INPUT_HARDWARE:
                n(b, input.hi.uMsg); n(b, input.hi.wParamL, 2); n(b, input.hi.wParamH, 2); break;
            default: return fail(error, "input intent contains an unknown INPUT union discriminator");
            }
        }
        break;
    case InputSideEffectApi::InjectTouchInput:
        if (i.touch_contacts.empty() || i.touch_contacts.size() > 128 || !i.inputs.empty() || !i.pointer_inputs.empty())
            return fail(error, "input intent has an empty, excessive or mixed touch batch");
        n(b, i.touch_contacts.size(), 2);
        for (const auto& p : i.touch_contacts) {
            if (p.pointerInfo.pointerType != PT_TOUCH) return fail(error, "touch intent has a different pointer type");
            touch(b, p);
        }
        break;
    case InputSideEffectApi::InjectSyntheticPointerInput:
        if (i.pointer_inputs.empty() || i.pointer_inputs.size() > 128 || !i.inputs.empty() || !i.touch_contacts.empty())
            return fail(error, "input intent has an empty, excessive or mixed synthetic pointer batch");
        n(b, i.pointer_inputs.size(), 2);
        for (const auto& p : i.pointer_inputs) {
            n(b, p.type);
            if (p.type == PT_TOUCH && p.touchInfo.pointerInfo.pointerType == PT_TOUCH) touch(b, p.touchInfo);
            else if (p.type == PT_PEN && p.penInfo.pointerInfo.pointerType == PT_PEN) pen(b, p.penInfo);
            else return fail(error, "synthetic pointer intent has inconsistent union discriminators");
        }
        break;
    }
    if (b.size() > 32768) return fail(error, "canonical input intent exceeds the journal payload bound");
    payload.swap(b); return true;
}
bool encode_control_cleanup_input_result(const InputSideEffectResult& r, Bytes& payload, std::string* error) {
    if (error) error->clear(); payload.clear();
    if (!known_api(r.api) || !r.sequence ||
        (r.api == InputSideEffectApi::SendInput ? (!r.return_value && r.api_succeeded) :
            (r.return_value > 1 || r.api_succeeded != (r.return_value != 0))))
        return fail(error, "input result API, sequence or normalized return value is invalid");
    Bytes b{'C', 'I', 'R', '1'}; n(b, static_cast<uint8_t>(r.api), 1); n(b, r.sequence, 8);
    n(b, r.return_value); n(b, r.last_error); n(b, r.api_succeeded, 1); payload.swap(b); return true;
}

struct ControlCleanupInputJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    uint64_t resource = 0;
    mutable std::mutex mutex;
    uint64_t sequence = 0;
    InputSideEffectApi api{};
    size_t count = 0;
    bool pending = false, failed = false, fatal = false, retiring = false, verified = false;
    bool authorized = false;
    Bytes intent_data, result_data;
    std::string error;
};
ControlCleanupInputJournal::ControlCleanupInputJournal(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ControlCleanupInputJournal::~ControlCleanupInputJournal() = default;
std::shared_ptr<ControlCleanupInputJournal> ControlCleanupInputJournal::create(
    std::shared_ptr<ControlCleanupJournal> journal, const ControlCleanupContext& context, uint64_t resource,
    std::string* error, size_t initial_cleanup_records) {
    if (error) error->clear();
    if (!journal) { fail(error, "input journal requires a durable session store"); return {}; }
    auto sessions = journal->sessions();
    auto session = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context.session_id == context.session_id; });
    if (session == sessions.end() || session->context != context || session->ended) {
        fail(error, "input journal does not match the exact live session context"); return {};
    }
    auto impl = std::make_unique<Impl>(); impl->journal = journal; impl->context = context; impl->resource = resource;
    auto owner = std::shared_ptr<ControlCleanupInputJournal>(new ControlCleanupInputJournal(std::move(impl)));
    if (!journal->prepare_with_cleanup(context.session_id, resource, ControlCleanupResourceKind::Input,
        {'C', 'I', 'P', '2'}, initial_cleanup_records, error)) return {};
    return owner;
}
InputSideEffectObserver ControlCleanupInputJournal::observer() {
    auto self = shared_from_this();
    return {[self](const auto& i) { return self->prepare(i); }, [self](const auto& r) { return self->complete(r); },
        [self](uint64_t sequence) { return self->recover_cleanup(sequence); }};
}
bool ControlCleanupInputJournal::prepare(const InputSideEffectIntent& intent) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->failed || impl_->fatal || impl_->verified) return false;
    Bytes data;
    if (impl_->pending || intent.sequence != impl_->sequence + 1 ||
        (!impl_->retiring && intent.cleanup) ||
        !encode_control_cleanup_input_intent(intent, data, &impl_->error)) {
        if (impl_->error.empty()) impl_->error = "input observer intent is reused, out of order or unresolved";
        impl_->fatal = true; return false;
    }
    // Retain exact owner evidence BEFORE the first fallible storage operation.
    // Until prepare returns true, the API has not been authorized.
    impl_->intent_data = std::move(data); impl_->result_data.clear();
    impl_->sequence = intent.sequence; impl_->api = intent.api; impl_->pending = true; impl_->authorized = false;
    impl_->count = intent.api == InputSideEffectApi::SendInput ? intent.inputs.size() :
        intent.api == InputSideEffectApi::InjectTouchInput ? intent.touch_contacts.size() : intent.pointer_inputs.size();
    if (impl_->retiring && !intent.cleanup) {
        // Retirement can win a race with an already queued ordinary item.
        // No API was authorized: preserve a veto, rather than poisoning the
        // original owner's ability to release previously accepted input.
        impl_->failed = true; impl_->error = "input retirement closed ordinary admission before the API"; return false;
    }
    if (!intent.cleanup && intent.cleanup_records_required) {
        const auto sessions = impl_->journal->sessions();
        const auto session = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == impl_->context; });
        if (session == sessions.end()) { impl_->fatal = true; return false; }
        const auto resource = std::find_if(session->resources.begin(), session->resources.end(), [&](const auto& r) { return r.id == impl_->resource; });
        if (resource == session->resources.end()) { impl_->fatal = true; return false; }
        if (intent.cleanup_records_required > resource->cleanup_records_remaining &&
            !impl_->journal->reserve_cleanup(impl_->context.session_id, impl_->resource,
                intent.cleanup_records_required, &impl_->error)) { impl_->failed = true; return false; }
    }
    const bool saved = intent.cleanup
        ? impl_->journal->cleanup_intent(impl_->context.session_id, impl_->resource, intent.sequence, impl_->intent_data, &impl_->error)
        : impl_->journal->effect_intent(impl_->context.session_id, impl_->resource, intent.sequence, impl_->intent_data, &impl_->error);
    if (!saved) { impl_->failed = true; return false; }
    impl_->authorized = true;
    return true;
}
bool ControlCleanupInputJournal::complete(const InputSideEffectResult& result) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->failed || impl_->fatal || impl_->verified) return false;
    Bytes data;
    if (!impl_->pending || !impl_->authorized || result.sequence != impl_->sequence || result.api != impl_->api ||
        (result.api == InputSideEffectApi::SendInput && (result.return_value > impl_->count ||
            result.api_succeeded != (result.return_value == impl_->count))) ||
        !encode_control_cleanup_input_result(result, data, &impl_->error)) {
        if (impl_->error.empty()) impl_->error = "input observer result does not match the pending API boundary";
        impl_->fatal = true; return false;
    }
    impl_->result_data = std::move(data);
    if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, result.sequence, impl_->result_data, &impl_->error)) {
        impl_->failed = true; return false;
    }
    impl_->pending = false; return true;
}
bool ControlCleanupInputJournal::recover_cleanup(uint64_t sequence) {
    std::string error;
    if (!begin_retirement(&error)) { std::lock_guard lock(impl_->mutex); impl_->error = error; return false; }
    std::lock_guard lock(impl_->mutex);
    if (impl_->fatal || sequence != impl_->sequence) return false;
    if (impl_->journal->requires_reopen() && !impl_->journal->reconcile(&impl_->error)) return false;
    const auto sessions = impl_->journal->sessions();
    const auto session = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == impl_->context; });
    if (session == sessions.end()) return false;
    const auto resource = std::find_if(session->resources.begin(), session->resources.end(), [&](const auto& r) {
        return r.id == impl_->resource && r.kind == ControlCleanupResourceKind::Input; });
    if (resource == session->resources.end()) return false;
    const auto reject = [&] { impl_->fatal = true; impl_->error = "original input intent/result conflicts with durable history"; return false; };
    if (!sequence) {
        if (resource->effect_sequence || resource->effect_pending) return reject();
    } else if (!impl_->authorized) {
        if (resource->effect_sequence == sequence && !resource->effect_pending) {
            if (!resource->effect_not_submitted || resource->effect_intent != impl_->intent_data) return reject();
        } else {
            if (resource->effect_pending ? (resource->effect_sequence != sequence || resource->effect_intent != impl_->intent_data) :
                (resource->effect_sequence + 1 != sequence)) return reject();
            if (!impl_->journal->effect_not_submitted(impl_->context.session_id, impl_->resource, sequence, impl_->intent_data, &impl_->error))
                return false;
        }
    } else {
        if (impl_->result_data.empty()) { impl_->error = "original API result was never observed; cleanup remains unknown"; return false; }
        if (resource->effect_sequence != sequence || resource->effect_intent != impl_->intent_data || resource->effect_not_submitted)
            return reject();
        if (resource->effect_pending) {
            if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, sequence, impl_->result_data, &impl_->error)) return false;
        } else if (resource->effect_result != impl_->result_data) return reject();
    }
    impl_->pending = impl_->failed = false; impl_->error.clear(); return true;
}
bool ControlCleanupInputJournal::begin_retirement(std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->retiring || impl_->verified) { if (error) error->clear(); return true; }
    if (impl_->journal->requires_reopen() && !impl_->journal->reconcile(error)) return false;
    const auto sessions = impl_->journal->sessions();
    const auto session = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == impl_->context; });
    if (session == sessions.end()) return fail(error, "input owner session disappeared during reconciliation");
    const auto resource = std::find_if(session->resources.begin(), session->resources.end(), [&](const auto& r) { return r.id == impl_->resource; });
    if (resource == session->resources.end()) return fail(error, "input owner resource disappeared during reconciliation");
    if (resource->disposition == ControlCleanupDisposition::Retiring || resource->disposition == ControlCleanupDisposition::Verified) {
        impl_->retiring = true;
        impl_->verified = resource->disposition == ControlCleanupDisposition::Verified;
        if (error) error->clear();
        return true;
    }
    if (!impl_->journal->retire(impl_->context.session_id, impl_->resource, error)) return false;
    impl_->retiring = true; return true;
}
bool ControlCleanupInputJournal::complete_retirement(const InputCleanupStatus& status, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (error) error->clear();
    if (!impl_->retiring) return fail(error, "input retirement must be durably begun before its final proof");
    if (!status.complete()) return fail(error, "input owner has not verified thread join and every desktop's held state");
    if (impl_->failed || impl_->fatal || impl_->pending) return fail(error, "input boundary evidence has not been reconciled by its original owner");
    if (impl_->verified) return true;
    if (impl_->journal->requires_reopen() && !impl_->journal->reconcile(error)) return false;
    const auto sessions = impl_->journal->sessions();
    const auto session = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == impl_->context; });
    if (session == sessions.end()) return fail(error, "input owner session disappeared during reconciliation");
    const auto resource = std::find_if(session->resources.begin(), session->resources.end(), [&](const auto& r) { return r.id == impl_->resource; });
    if (resource == session->resources.end()) return fail(error, "input owner resource disappeared during reconciliation");
    if (resource->effect_pending) return fail(error, "input API result remains unresolved");
    if (resource->disposition == ControlCleanupDisposition::Verified) { impl_->verified = true; return true; }
    if (!impl_->journal->verify(impl_->context.session_id, impl_->resource, cleanup_proof(status), error)) return false;
    impl_->verified = true; return true;
}
std::string ControlCleanupInputJournal::error() const { std::lock_guard lock(impl_->mutex); return impl_->error; }
} // namespace chast
