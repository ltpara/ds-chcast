#define NOMINMAX
#include "chast/power_request.h"
#include <windows.h>
#include <mutex>
#include <utility>
#include <optional>

namespace chast {
namespace {
class WindowsSessionPowerRequest final : public ISessionPowerRequest {
public:
    WindowsSessionPowerRequest(PowerRequestObserver observer = {}, PowerRequestApiProvider api = {})
        : observer_(std::move(observer)), api_(std::move(api)), observed_(!observer_.object_id.empty()) {}
    ~WindowsSessionPowerRequest() override {
        try { cleanup(); } catch (...) {}
        // Legacy callers have no durable observer. The observed path never
        // bypasses a rejected intent with an unrecorded destructor CloseHandle.
        if (!observed_ && handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    }
    void initialize(bool keep_display_on, std::string* error) {
        std::lock_guard lock(mutex_);
        if (error) error->clear();
        try {
            if (!call(PowerRequestApi::Create, PowerRequestRequirement::None, false, error)) return;
            if (!call(PowerRequestApi::Set, PowerRequestRequirement::System, false, error)) return;
            if (keep_display_on) call(PowerRequestApi::Set, PowerRequestRequirement::Display, false, error);
        } catch (...) {
            unknown_ = ordinary_closed_ = true;
            if (error) *error = "power initialization lost its original API outcome";
        }
    }
    PowerCleanupStatus cleanup() override {
        std::lock_guard lock(mutex_);
        PowerCleanupStatus status;
        status.observed = true;
        ordinary_closed_ = true;
        bool known = !unknown_;
        if (known && observed_) {
            if (unsent_intent_) {
                try { if (observer_.not_submitted(*unsent_intent_)) unsent_intent_.reset(); } catch (...) {}
            }
            // The original API return may have reached the observer before
            // its acknowledgment was lost. Resubmit only these exact bits.
            if (unsaved_result_) {
                try { if (observer_.complete(*unsaved_result_)) unsaved_result_.reset(); } catch (...) {}
            }
            try { known = observer_.recover_cleanup && observer_.recover_cleanup(sequence_); } catch (...) { known = false; }
            observer_failed_ = !known;
            if (known) { unsaved_result_.reset(); unsent_intent_.reset(); }
        }
        if (!known) status.error = "original power API outcome is not reconciled";
        if (known && handle_ != INVALID_HANDLE_VALUE) {
            if (display_) call(PowerRequestApi::Clear, PowerRequestRequirement::Display, true, &status.error);
            if (system_ && !observer_failed_ && !unknown_)
                call(PowerRequestApi::Clear, PowerRequestRequirement::System, true, &status.error);
            if (!display_ && !system_ && !observer_failed_ && !unknown_)
                call(PowerRequestApi::Close, PowerRequestRequirement::None, true, &status.error);
        }
        status.effects_known = known && !observer_failed_ && !unknown_;
        status.display_released = !display_;
        status.system_released = !system_;
        status.handle_closed = handle_ == INVALID_HANDLE_VALUE;
        status.object_id = observer_.object_id;
        status.api_sequence = sequence_;
        return status;
    }
    bool usable() const { return system_; }
private:
    bool call(PowerRequestApi api, PowerRequestRequirement requirement, bool cleanup, std::string* error) {
        if (observer_failed_ || unknown_ || (!cleanup && ordinary_closed_) || sequence_ == UINT64_MAX) {
            if (error && error->empty()) *error = "power API admission is closed";
            return false;
        }
        PowerRequestIntent intent; std::wstring reason;
        try {
            intent.object_id = observer_.object_id;
            intent.api = api; intent.requirement = requirement; intent.cleanup = cleanup;
            intent.handle_value = api == PowerRequestApi::Create ? 0 : reinterpret_cast<uintptr_t>(handle_);
            if (api == PowerRequestApi::Create) {
                intent.context_version = POWER_REQUEST_CONTEXT_VERSION; intent.context_flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
                intent.reason = "chast: an authenticated remote session is active";
                if (observed_) intent.reason += " [" + observer_.object_id + "]";
                reason.assign(intent.reason.begin(), intent.reason.end());
            }
        } catch (...) {
            ordinary_closed_ = true;
            if (error && error->empty()) *error = "power API preparation failed before authorization";
            return false;
        }
        intent.sequence = ++sequence_;
        if (observed_) {
            bool allowed = false;
            try { allowed = observer_.prepare && observer_.prepare(intent); } catch (...) {}
            if (!allowed) {
                observer_failed_ = ordinary_closed_ = true;
                unsent_intent_ = std::move(intent);
                try { if (observer_.not_submitted(*unsent_intent_)) unsent_intent_.reset(); } catch (...) {}
                if (error && error->empty()) *error = "power intent was not durably authorized";
                return false;
            }
        }
        PowerRequestApiReturn raw;
        try {
            if (api_) raw = api_(intent);
            else {
                SetLastError(ERROR_SUCCESS);
                if (api == PowerRequestApi::Create) {
                    REASON_CONTEXT context{}; context.Version = intent.context_version; context.Flags = intent.context_flags;
                    context.Reason.SimpleReasonString = const_cast<wchar_t*>(reason.c_str());
                    raw.value = reinterpret_cast<uintptr_t>(PowerCreateRequest(&context));
                    raw.last_error = raw.value == UINT64_MAX || raw.value == UINT32_MAX ? GetLastError() : ERROR_SUCCESS;
                } else {
                    const POWER_REQUEST_TYPE type = requirement == PowerRequestRequirement::Display
                        ? PowerRequestDisplayRequired : PowerRequestSystemRequired;
                    BOOL value = api == PowerRequestApi::Set ? PowerSetRequest(handle_, type) :
                        api == PowerRequestApi::Clear ? PowerClearRequest(handle_, type) : CloseHandle(handle_);
                    raw.value = static_cast<uint32_t>(value); raw.last_error = value ? ERROR_SUCCESS : GetLastError();
                }
            }
        } catch (...) {
            unknown_ = ordinary_closed_ = true;
            if (error && error->empty()) *error = "original power backend did not return an API outcome";
            return false;
        }
        const bool succeeded = api == PowerRequestApi::Create ? raw.value != UINT64_MAX && raw.value != UINT32_MAX && raw.value != 0 : raw.value != 0;
        // Retain actual API state before a completion write can fail.
        if (api == PowerRequestApi::Create && succeeded) handle_ = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(raw.value));
        if (api == PowerRequestApi::Set && succeeded) (requirement == PowerRequestRequirement::Display ? display_ : system_) = true;
        if (api == PowerRequestApi::Clear && succeeded) (requirement == PowerRequestRequirement::Display ? display_ : system_) = false;
        if (api == PowerRequestApi::Close && succeeded) handle_ = INVALID_HANDLE_VALUE;
        bool saved = true;
        if (observed_) {
            saved = false;
            unsaved_result_ = PowerRequestResult{intent.sequence, api, raw.value, raw.last_error, succeeded};
            try { saved = observer_.complete && observer_.complete(*unsaved_result_); } catch (...) {}
            if (saved) unsaved_result_.reset();
            if (!saved) observer_failed_ = ordinary_closed_ = true;
        }
        if ((!succeeded || !saved) && error && error->empty())
            *error = saved ? "power API failed (error " + std::to_string(raw.last_error) + ")" : "original power API result was not durably saved";
        return succeeded && saved;
    }
    std::mutex mutex_;
    PowerRequestObserver observer_;
    PowerRequestApiProvider api_;
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    uint64_t sequence_ = 0;
    bool system_ = false, display_ = false, observed_ = false;
    bool observer_failed_ = false, ordinary_closed_ = false, unknown_ = false;
    std::optional<PowerRequestResult> unsaved_result_;
    std::optional<PowerRequestIntent> unsent_intent_;
};
}

std::unique_ptr<ISessionPowerRequest> create_session_power_request(
    bool keep_display_on, std::string* error) {
    if (error) error->clear();
    auto request = std::make_unique<WindowsSessionPowerRequest>();
    request->initialize(keep_display_on, error);
    if (!request->usable()) return {};
    return request;
}
std::shared_ptr<ISessionPowerRequest> create_observed_session_power_request(
    bool keep_display_on, std::string* error, PowerRequestObserver observer, PowerRequestApiProvider api) {
    if (error) error->clear();
    if (observer.object_id.empty() || !observer.prepare || !observer.complete || !observer.recover_cleanup ||
        !observer.retain_original || !observer.not_submitted) {
        if (error) *error = "power request requires a complete original-owner observer";
        return {};
    }
    auto retain = observer.retain_original;
    auto request = std::make_shared<WindowsSessionPowerRequest>(std::move(observer), std::move(api));
    if (!retain(request)) { if (error) *error = "power owner could not be retained before its first API"; return {}; }
    request->initialize(keep_display_on, error);
    return request;
}
}
