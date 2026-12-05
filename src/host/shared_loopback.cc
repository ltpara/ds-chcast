#include "host/shared_loopback.h"
#include <chrono>
#include <deque>

namespace chast {
namespace {

// A stalled reader must not replay half a second of old sound when it
// resumes. The packet cap bounds bytes; this bounds age, which is what the
// far side actually experiences as latency.
constexpr uint64_t kMaxQueuedAudioAgeMs = 500;
// Bound work under the shared mutex even if a source keeps returning obsolete
// packets. A normal device queue holds at most 32 packets.
constexpr size_t kMaxCapturePacketsPerPoll = 32;

uint64_t steady_now_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

bool is_stale(const EncodedAudio& packet, uint64_t now) {
    return now > packet.capture_ms && now - packet.capture_ms > kMaxQueuedAudioAgeMs;
}

uint64_t drop_stale(std::deque<EncodedAudio>& packets, uint64_t now) {
    uint64_t dropped = 0;
    while (!packets.empty() && is_stale(packets.front(), now)) {
        packets.pop_front();
        ++dropped;
    }
    return dropped;
}

struct AudioSubscription {
    std::shared_ptr<detail::MediaSubscriptionCleanup> cleanup = std::make_shared<detail::MediaSubscriptionCleanup>();
    ~AudioSubscription() { packets.clear(); cleanup->released = true; }
    std::deque<EncodedAudio> packets;
    uint64_t dropped = 0;
    uint64_t stale_dropped = 0;
    bool active = false;
};
}
struct SharedLoopback::Source {
    std::shared_ptr<detail::MediaSourceCleanup> cleanup = std::make_shared<detail::MediaSourceCleanup>();
    std::mutex mutex;
    std::unique_ptr<ILoopbackCapture> capture;
    std::vector<std::weak_ptr<AudioSubscription>> subscribers;
    bool started = false;
    uint64_t generation = 0;

    // Caller holds mutex. Polling the source generation also observes an
    // interruption that produced no new packet (for example endpoint loss).
    void refresh_capture_generation() {
        const auto current = capture->capture_generation();
        if (current == generation) return;
        generation = current;
        for (const auto& weak : subscribers) {
            if (auto sub = weak.lock()) {
                sub->dropped += sub->packets.size();
                sub->packets.clear();
            }
        }
    }
    ~Source() {
        if (started) capture->stop();
        capture.reset();
        std::lock_guard lock(cleanup->mutex);
        cleanup->joined = true;
    }
};

class SharedLoopback::Reader final : public ILoopbackCapture {
public:
    explicit Reader(std::shared_ptr<Source> source) : source_(std::move(source)) {
        std::lock_guard<std::mutex> lock(source_->mutex);
        source_->subscribers.push_back(sub_);
        ++source_->cleanup->subscribers;
    }
    ~Reader() override {
        stop();
        sub_->cleanup->detached = true;
        --source_->cleanup->subscribers;
    }
    MediaCleanupObservation observe_cleanup() const {
        return detail::observe_media_cleanup(sub_->cleanup, source_->cleanup, "audio");
    }
    void start() override {
        std::lock_guard<std::mutex> lock(source_->mutex);
        sub_->active = true;
        if (!source_->started) {
            source_->capture->start();
            source_->started = true;
        }
    }
    void stop() override {
        std::lock_guard<std::mutex> lock(source_->mutex);
        sub_->active = false;
        sub_->packets.clear();
    }
    bool take_packet(EncodedAudio& packet) override {
        std::lock_guard<std::mutex> lock(source_->mutex);
        if (!sub_->active) return false;
        source_->refresh_capture_generation();
        sub_->stale_dropped += drop_stale(sub_->packets, steady_now_ms());
        for (size_t read = 0; sub_->packets.empty() && read < kMaxCapturePacketsPerPoll; ++read) {
            EncodedAudio next;
            const bool available = source_->capture->take_packet(next);
            source_->refresh_capture_generation();
            if (!available) break;
            const uint64_t now = steady_now_ms();
            const bool retired = next.capture_generation != source_->generation;
            const bool stale = is_stale(next, now);
            for (auto it = source_->subscribers.begin(); it != source_->subscribers.end();) {
                auto sub = it->lock();
                if (!sub) { it = source_->subscribers.erase(it); continue; }
                ++it;
                if (!sub->active) continue;
                if (retired) {
                    ++sub->dropped;
                    continue;
                }
                sub->stale_dropped += drop_stale(sub->packets, now);
                if (stale) {
                    ++sub->stale_dropped;
                    continue;
                }
                if (sub->packets.size() >= 25) {
                    sub->packets.pop_front();
                    ++sub->dropped;
                }
                sub->packets.push_back(next);
            }
            source_->refresh_capture_generation();
        }
        source_->refresh_capture_generation();
        if (sub_->packets.empty()) return false;
        sub_->stale_dropped += drop_stale(sub_->packets, steady_now_ms());
        if (sub_->packets.empty()) return false;
        packet = std::move(sub_->packets.front());
        sub_->packets.pop_front();
        return true;
    }
    uint64_t capture_generation() const override {
        return source_->capture->capture_generation();
    }
    bool failed() const override {
        std::lock_guard<std::mutex> lock(source_->mutex);
        return source_->capture->failed();
    }
    std::string error() const override {
        std::lock_guard<std::mutex> lock(source_->mutex);
        return source_->capture->error();
    }
    AudioInfo info() const override {
        std::lock_guard<std::mutex> lock(source_->mutex);
        return source_->capture->info();
    }
    AudioCaptureStats stats() const override {
        std::lock_guard<std::mutex> lock(source_->mutex);
        AudioCaptureStats stats = source_->capture->stats();
        stats.dropped += sub_->dropped;
        stats.stale_dropped += sub_->stale_dropped;
        return stats;
    }
private:
    std::shared_ptr<Source> source_;
    std::shared_ptr<AudioSubscription> sub_ = std::make_shared<AudioSubscription>();
};

std::unique_ptr<ILoopbackCapture> SharedLoopback::subscribe(Factory factory, std::string* error) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto source = source_.lock();
    if (!source) {
        auto capture = factory(error);
        if (!capture) return nullptr;
        source = std::make_shared<Source>();
        source->capture = std::move(capture);
        source->generation = source->capture->capture_generation();
        source_ = source;
    }
    return std::make_unique<Reader>(std::move(source));
}

MediaCleanupObservation SharedLoopback::observe_cleanup(const ILoopbackCapture& capture) {
    const auto* reader = dynamic_cast<const Reader*>(&capture);
    return reader ? reader->observe_cleanup() : MediaCleanupObservation{};
}
} // namespace chast
