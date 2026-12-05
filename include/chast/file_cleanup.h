#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace chast {

enum class FileCleanupDisposition { Unknown, NoFiles, Removed, ResumePreserved, Published };
struct FileCleanupStatus {
    std::string resource;
    std::string name;
    uint32_t transfer_id = 0;
    bool observed = false;
    bool cleanup_requested = false;
    bool calls_drained = false;
    bool file_closed = false;
    bool hash_closed = false;
    bool worker_joined = true; // No asynchronous worker for synchronous resources.
    bool access_released = true; // No access lease for resources that do not use one.
    bool artifacts_resolved = false;
    bool in_progress = false;
    bool retryable = true;
    uint64_t cleanup_attempts = 0;
    FileCleanupDisposition disposition = FileCleanupDisposition::Unknown;
    std::string error;
    bool complete() const {
        return observed && cleanup_requested && calls_drained && file_closed && hash_closed && worker_joined && access_released &&
            artifacts_resolved && !in_progress && error.empty();
    }
};

namespace detail {
struct FileCleanupResult { std::mutex mutex; FileCleanupStatus status; };
}

class FileCleanupObservation {
    struct State {
        std::shared_ptr<detail::FileCleanupResult> result;
        std::function<FileCleanupStatus()> read;
        std::function<bool()> retry;
        std::atomic<bool> scheduled{false};
    };
public:
    FileCleanupObservation() = default;
    FileCleanupObservation(std::shared_ptr<detail::FileCleanupResult> result, std::function<bool()> retry = {})
        : state_(std::make_shared<State>()) { state_->result = std::move(result); state_->retry = std::move(retry); }
    FileCleanupObservation(std::function<FileCleanupStatus()> read, std::function<bool()> retry = {})
        : state_(std::make_shared<State>()) { state_->read = std::move(read); state_->retry = std::move(retry); }
    FileCleanupStatus status() const {
        if (!state_) return {};
        if (state_->read) return state_->read();
        std::lock_guard lock(state_->result->mutex); return state_->result->status;
    }
    bool complete() const { return status().complete(); }
    bool retry() const {
        const auto result = status();
        if (result.complete()) return true;
        return state_ && state_->retry && result.cleanup_requested && result.retryable && state_->retry();
    }
    bool schedule_retry() const {
        const auto result = status();
        if (!state_ || !state_->retry || !result.cleanup_requested || !result.retryable || result.complete() ||
            state_->scheduled.exchange(true)) return false;
        try {
            std::thread([state = state_] {
                try { (void)state->retry(); } catch (...) {}
                state->scheduled = false;
            }).detach();
            return true;
        } catch (...) { state_->scheduled = false; return false; }
    }
private:
    std::shared_ptr<State> state_;
};

} // namespace chast
