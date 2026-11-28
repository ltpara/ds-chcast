#pragma once

#include "chast/audio.h"

#include <atomic>
#include <deque>
#include <mutex>

namespace chast {

// Called only by the capture/encode thread at an endpoint boundary. Packet
// consumers share queue_mutex; codec operations remain single-threaded.
// Publish an optional generation while holding the same queue lock so a
// reader cannot mistake a packet taken after invalidation for the old source.
inline void discard_capture_audio(IAudioEncoder* encoder,
                                  std::deque<EncodedAudio>& queue,
                                  std::mutex& queue_mutex,
                                  std::atomic<uint64_t>& dropped,
                                  std::atomic<uint64_t>* generation = nullptr) {
    if (encoder) {
        encoder->discard_pending();
    }
    std::lock_guard<std::mutex> lock(queue_mutex);
    dropped.fetch_add(static_cast<uint64_t>(queue.size()));
    queue.clear();
    if (generation) {
        generation->fetch_add(1);
    }
}

}  // namespace chast
