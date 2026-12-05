#pragma once
#include "chast/protocol.h"

#include <string>
#include <vector>

namespace chast {
struct ElevationCleanupStatus {
    bool supported = false;
    bool cancellation_requested = false;
    bool startup_finished = false;
    bool calls_drained = false;
    bool no_external_effects = false;
    bool cleanup_acknowledged = false;
    bool process_exit_observed = false;
    bool handoff_completed = false;
    std::string error;
    bool complete() const {
        return supported && startup_finished && calls_drained && error.empty() &&
            (handoff_completed || (cancellation_requested &&
                (no_external_effects || (cleanup_acknowledged && process_exit_observed))));
    }
};
// A decoded frame returned by a per-viewer elevated desktop capture source.
// Pixels are tightly packed, top-down BGRA and are bounded by the caller before
// they reach an encoder.
struct ElevationCaptureFrame final {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t frame_number = 0;
    std::vector<uint8_t> bgra;
};

// A local UAC launch runs independently of video/network service threads.
// Restarting means the elevated child is authenticated and ready for handoff.
// The host sends that result before commit(); cancelling before commit must
// leave the original host serving and prevent the new child from taking over.
class IElevationTask {
public:
    virtual ~IElevationTask() = default;
    virtual ElevationState poll() = 0;
    virtual void commit() = 0;
    virtual void cancel() = 0;
    // Cancellation is not proof that a pending launch, RPC or child ended.
    // Legacy implementations without evidence stay explicitly unknown.
    virtual ElevationCleanupStatus cleanup_status() const { return {}; }

    // Legacy whole-host elevation tasks do not expose capture. Portable helper
    // tasks opt in after their per-viewer WorkerReady proof has been verified.
    virtual bool capture_ready() const { return false; }
    virtual bool capture_frame(ElevationCaptureFrame*, std::string* error) {
        if (error) *error = "this elevation task has no per-viewer capture source";
        return false;
    }
};
} // namespace chast
