#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace chast {
struct PowerCleanupStatus {
    bool observed = false;
    bool system_released = false;
    bool display_released = false;
    bool handle_closed = false;
    std::string error;
    bool effects_known = true;
    std::string object_id;
    uint64_t api_sequence = 0;
    bool complete() const { return observed && effects_known && system_released && display_released && handle_closed && error.empty(); }
};
// One authenticated connection owns one request. Destruction releases only
// this connection's requirements; other connections keep their own requests.
class ISessionPowerRequest {
public:
    virtual ~ISessionPowerRequest() = default;
    // Unsupported backends remain unknown. Destruction alone is not proof.
    virtual PowerCleanupStatus cleanup() { return {}; }
};

enum class PowerRequestApi : uint8_t { Create = 1, Set, Clear, Close };
enum class PowerRequestRequirement : uint8_t { None = 0, System, Display };
struct PowerRequestIntent {
    std::string object_id; // producer-generated object nonce, never a reusable HANDLE
    uint64_t sequence = 0;
    PowerRequestApi api = PowerRequestApi::Create;
    PowerRequestRequirement requirement = PowerRequestRequirement::None;
    uint64_t handle_value = 0; // original process only; inert in a reopened journal
    uint32_t context_version = 0, context_flags = 0;
    std::string reason;
    bool cleanup = false;
};
struct PowerRequestResult {
    uint64_t sequence = 0;
    PowerRequestApi api = PowerRequestApi::Create;
    uint64_t return_value = UINT64_MAX; // HANDLE bits for Create, raw BOOL bits otherwise
    uint32_t last_error = 0;
    bool succeeded = false;
};
struct PowerRequestObserver {
    std::string object_id;
    std::function<bool(const PowerRequestIntent&)> prepare;
    std::function<bool(const PowerRequestResult&)> complete;
    std::function<bool(uint64_t)> recover_cleanup;
    // Retain this actual backend before its first API. The adapter never owns
    // the backend itself, so no backend/observer reference cycle is created.
    std::function<bool(std::shared_ptr<ISessionPowerRequest>)> retain_original;
    // The original backend proves that prepare never returned authorization
    // to it. Retirement persists this exact intent as NotSubmitted.
    std::function<bool(const PowerRequestIntent&)> not_submitted;
};
struct PowerRequestApiReturn { uint64_t value = UINT64_MAX; uint32_t last_error = 0; };
// Explicit synthetic OS boundary for isolated tests; production leaves empty.
using PowerRequestApiProvider = std::function<PowerRequestApiReturn(const PowerRequestIntent&)>;

// Prevent automatic system sleep, and optionally display idle power-off.
// A display request failure retains system protection and reports the error.
std::unique_ptr<ISessionPowerRequest> create_session_power_request(
    bool keep_display_on, std::string* error);
// Returns the retained original owner even after a partial preparation/API
// failure. Failed preparation never authorizes an API; cleanup must reconcile
// the original outcome and cannot re-enable Create/Set.
std::shared_ptr<ISessionPowerRequest> create_observed_session_power_request(
    bool keep_display_on, std::string* error, PowerRequestObserver,
    PowerRequestApiProvider synthetic_api = {});
}
