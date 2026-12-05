#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace chast {

enum class DisplayCleanupOutcome { Unknown, Unchanged, Restored, PreservedExternal, Failed };

struct DisplayCleanupStatus {
    std::string resource;
    uint64_t recovery_id = 0;
    bool observed = false;
    bool owner_released = false;
    bool restoration_required = false;
    bool in_progress = false;
    uint64_t restore_attempts = 0;
    DisplayCleanupOutcome outcome = DisplayCleanupOutcome::Unknown;
    std::string error;

    bool complete() const {
        return observed && owner_released && !in_progress && error.empty() &&
            (!restoration_required || outcome == DisplayCleanupOutcome::Unchanged ||
                outcome == DisplayCleanupOutcome::Restored ||
                outcome == DisplayCleanupOutcome::PreservedExternal);
    }
};

namespace detail {
// Results only. Observation holders never own a display backend or worker.
struct DisplayCleanupResult {
    std::mutex mutex;
    DisplayCleanupStatus status;
};
} // namespace detail

class DisplayCleanupObservation {
public:
    DisplayCleanupObservation() = default;
    explicit DisplayCleanupObservation(std::shared_ptr<detail::DisplayCleanupResult> result)
        : result_(std::move(result)) {}
    DisplayCleanupStatus status() const {
        if (!result_) return {};
        std::lock_guard lock(result_->mutex);
        return result_->status;
    }
    bool complete() const { return status().complete(); }
private:
    std::shared_ptr<detail::DisplayCleanupResult> result_;
};

} // namespace chast
