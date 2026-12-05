#pragma once

#include "chast/encoder.h"
#include "chast/host_recording_upload.h"
#include <functional>
#include <memory>
#include <string>

namespace chast {

struct RecordingCleanupStatus {
    bool worker_joined = false;
    bool writer_failed = false;
    bool publication_failed = false;
    size_t queued_frames = 0;
    size_t queued_bytes = 0;
    std::string error;
    bool complete() const {
        return worker_joined && !writer_failed && !publication_failed &&
            queued_frames == 0 && queued_bytes == 0;
    }
};

struct HostRecordingOptions {
    bool enabled = false;
    // Explicit absolute UTF-8 directory, chosen by the local operator.
    std::string directory;
    // Value-owned callback; must remain valid until the shared source stops.
    std::function<void(const std::string&)> log;
    // Called on the disk worker after an MP4 trailer and file close succeed.
    // The path names a complete local segment; consumers must preserve it.
    // Throw if durable handoff fails; recording continues, but its final
    // cleanup result retains the failed publication for the operator.
    std::function<void(const HostRecordingSegment&)> segment_finalized;
};

struct HostSettings;
HostRecordingOptions make_host_recording_options(const HostSettings& settings,
    const std::function<void(const std::string&)>& log = {});

// One bounded disk worker per shared source. Only compressed bytes are copied;
// recording never retains capture textures or waits for disk on submit().
class StreamRecorder {
public:
    StreamRecorder(HostRecordingOptions options, const std::wstring& source);
    ~StreamRecorder();
    StreamRecorder(const StreamRecorder&) = delete;
    StreamRecorder& operator=(const StreamRecorder&) = delete;
    bool needs_keyframe(uint64_t pts_ms) const;
    // Called serially by the source thread. A discontinuity starts a new MP4
    // at the next IDR, including after queue overflow or a capture rebuild.
    void submit(VideoCodec codec, uint32_t width, uint32_t height, uint64_t generation,
                const std::vector<EncodedPacket>& packets, VideoChroma chroma = VideoChroma::Yuv420);
    // Drains and finalizes; only teardown waits for disk. pts uses the same
    // clock as packets, preserving the duration of an unchanged last image.
    void finish(uint64_t end_pts_ms);
    RecordingCleanupStatus cleanup_status() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chast
