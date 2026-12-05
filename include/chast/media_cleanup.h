#pragma once

#include <functional>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace chast {

// Retirement of one connection's media subscription. A source still used by
// another viewer need not stop; the last subscriber must observe source
// teardown and, when enabled, successful recording finalization.
struct MediaCleanupStatus {
    std::string resource;
    bool observed = false;
    bool subscription_detached = false;
    bool callbacks_drained = false;
    bool source_stop_required = false;
    bool source_thread_joined = false;
    bool recording_required = false;
    bool recording_finalized = true;
    std::string error;

    bool complete() const {
        return observed && subscription_detached && callbacks_drained &&
            (!source_stop_required || (source_thread_joined && recording_finalized)) && error.empty();
    }
};

class MediaCleanupObservation {
public:
    MediaCleanupObservation() = default;
    explicit MediaCleanupObservation(std::function<MediaCleanupStatus()> read) : read_(std::move(read)) {}
    MediaCleanupStatus status() const { return read_ ? read_() : MediaCleanupStatus{}; }
    bool complete() const { return status().complete(); }
private:
    std::function<MediaCleanupStatus()> read_;
};

namespace detail {
struct MediaSubscriptionCleanup {
    std::atomic<bool> detached{false}, released{false};
};
struct MediaSourceCleanup {
    std::mutex mutex;
    std::atomic<size_t> subscribers{0};
    bool joined = false, recording_required = false, recording_finalized = true;
    std::string error;
};
inline MediaCleanupObservation observe_media_cleanup(
        std::shared_ptr<MediaSubscriptionCleanup> subscription,
        std::shared_ptr<MediaSourceCleanup> source, std::string resource) {
    struct Result { std::mutex mutex; MediaCleanupStatus final; bool done = false; };
    auto result = std::make_shared<Result>();
    return MediaCleanupObservation([subscription = std::move(subscription), source = std::move(source),
            resource = std::move(resource), result] {
        std::lock_guard result_lock(result->mutex);
        if (result->done) return result->final;
        MediaCleanupStatus status;
        status.resource = resource;
        status.observed = true;
        status.subscription_detached = subscription->detached.load();
        status.callbacks_drained = subscription->released.load();
        status.source_stop_required = source->subscribers.load() == 0;
        { std::lock_guard lock(source->mutex);
          status.source_thread_joined = source->joined;
          status.recording_required = source->recording_required;
          status.recording_finalized = source->recording_finalized;
          if (status.source_stop_required) status.error = source->error; }
        // Freeze completed evidence: another subscriber leaving later cannot
        // turn an already retired connection's result back into pending.
        if (status.complete()) { result->done = true; result->final = status; }
        return status;
    });
}
} // namespace detail

} // namespace chast
