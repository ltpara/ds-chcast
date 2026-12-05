// The viewer records the stream it receives, not the decoded screen: the host
// encoded access units are muxed unchanged (tools/mp4_recorder.h). An external
// player relies on properties FFmpeg's muxers get right for free but a custom
// Annex B -> MP4 rewrite does not: the first sample must sit at zero even
// though the host timestamps from the start of its session, the container
// (mvhd) and track (mdhd) durations must describe the same span, key frames
// must stay flagged so seeking works, and a picture-size change must open a
// new file rather than silently mixing two sample descriptions.
//
// The key-frame fixture is a real encoder access unit (AUD, SPS, PPS and the
// start of the IDR slice); the delta frames only need a syntactically valid
// non-IDR NAL because the muxer never parses slice data. No GPU, no network.
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <barrier>
#include <fstream>
#include <string>
#include <vector>
#include <filesystem>
#include <condition_variable>
#include <mutex>
#include <chrono>
#include <stdexcept>
#include <thread>

extern "C" {
#include <libavformat/avformat.h>
}

#include "mp4_recorder.h"
#include "../src/host/stream_recorder.h"
#include "chast/host_settings.h"

namespace {

// A complete 16x16 solid-color frame generated locally with Pillow/libavif.
// Includes temporal delimiter, sequence header and frame OBUs (no NAL units).
const uint8_t kAv1AccessUnit[] = {
    0x12, 0x00, 0x0a, 0x09, 0x18, 0x0c, 0xff, 0xda, 0x20, 0x21,
    0xa0, 0xd0, 0x80, 0x32, 0x19, 0x19, 0x47, 0x87, 0x86, 0x21,
    0x87, 0x9e, 0x79, 0xe6, 0x80, 0x00, 0x00, 0x75, 0x86, 0x4d,
    0xda, 0xe6, 0x5a, 0xc5, 0x61, 0x02, 0xb8, 0x6a, 0xf5, 0xd0,
};

// The first 528 bytes of a 2560x1440 H.264 key frame produced by the host
// encoder: access unit delimiter, SPS, PPS and the start of the IDR slice.
const unsigned char kKeyAccessUnit[] = {
    0x00, 0x00, 0x00, 0x01, 0x09, 0x10, 0x00, 0x00, 0x00, 0x01, 0x27, 0x64,
    0x00, 0x32, 0xac, 0x2b, 0x60, 0x14, 0x00, 0x5a, 0xd8, 0x0b, 0x50, 0x60,
    0x60, 0x64, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xf2,
    0x36, 0x87, 0x0c, 0xb8, 0x00, 0x00, 0x00, 0x01, 0x28, 0xee, 0x3c, 0xb0,
    0x00, 0x00, 0x01, 0x25, 0x88, 0x80, 0x23, 0xff, 0xcb, 0xdb, 0x33, 0xcb,
    0x47, 0x3c, 0x01, 0x20, 0x6c, 0xe9, 0xb9, 0x2f, 0x05, 0xdd, 0x8d, 0x25,
    0xf7, 0xec, 0x0c, 0x0c, 0xbd, 0x57, 0xc9, 0x14, 0x85, 0x59, 0x4d, 0xf9,
    0x35, 0xeb, 0xeb, 0xe3, 0xd1, 0xb1, 0x5b, 0xb5, 0x30, 0xc7, 0x69, 0x76,
    0x32, 0x5e, 0x52, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03,
    0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x21, 0x70, 0xb2, 0x10,
    0x68, 0x41, 0x4a, 0xa8, 0xe3, 0x5f, 0xd7, 0x3b, 0x0b, 0x89, 0xfc, 0x4d,
    0xf5, 0x68, 0x91, 0x32, 0xd7, 0x16, 0x58, 0x15, 0x8f, 0x09, 0x88, 0x69,
    0x68, 0x5b, 0xd9, 0xc4, 0x72, 0x15, 0xb4, 0x3e, 0xf4, 0x8e, 0x47, 0x09,
    0x80, 0x2d, 0x4a, 0x25, 0xf4, 0x29, 0xb3, 0x3c, 0x8e, 0x40, 0x2e, 0x3e,
    0x5b, 0x2f, 0x8b, 0xd7, 0x4a, 0x5d, 0xb7, 0xff, 0xa3, 0x61, 0x2a, 0x03,
    0xe4, 0x74, 0x66, 0xec, 0x23, 0x5b, 0xd2, 0x8b, 0x39, 0x6f, 0x51, 0xcd,
    0x72, 0x1c, 0x9d, 0x93, 0x6e, 0xc6, 0xe7, 0x1a, 0xe6, 0x2c, 0xcc, 0x44,
    0x98, 0x3c, 0xef, 0x2a, 0x65, 0xbb, 0x75, 0x94, 0x6b, 0x51, 0x99, 0x81,
    0xb7, 0xc4, 0x4a, 0x33, 0x0d, 0x6c, 0xf8, 0xb9, 0x61, 0x19, 0x5c, 0xd8,
    0xc1, 0xb9, 0x5f, 0x11, 0x48, 0x92, 0xce, 0x79, 0x62, 0xa0, 0xed, 0x9e,
    0x35, 0xcc, 0x53, 0xf9, 0x02, 0x9e, 0xc0, 0x26, 0x05, 0xe4, 0xd3, 0xae,
    0x43, 0xe4, 0x59, 0x7c, 0x7b, 0xff, 0x86, 0x04, 0x7e, 0xf7, 0xf0, 0xff,
    0x92, 0x88, 0xc9, 0xee, 0xc1, 0x8f, 0x58, 0x94, 0xfb, 0xbb, 0xcf, 0x70,
    0x86, 0x4b, 0x99, 0x9f, 0xe8, 0xad, 0xd6, 0xf3, 0x7a, 0x32, 0x69, 0x7b,
    0x24, 0x09, 0x17, 0xd6, 0x45, 0xf9, 0x54, 0x60, 0x4d, 0x97, 0x6f, 0x18,
    0xdf, 0xf0, 0x3f, 0x2f, 0x23, 0x89, 0xc2, 0x52, 0xb7, 0x6f, 0xe2, 0x81,
    0x3b, 0xa1, 0x8b, 0x32, 0x19, 0x28, 0x3a, 0xf7, 0x84, 0x8c, 0xb2, 0xb1,
    0x2a, 0x37, 0x6e, 0x6c, 0x4f, 0x04, 0xf5, 0x39, 0x0b, 0xc3, 0x6b, 0x8d,
    0x5f, 0xb3, 0x0d, 0xa3, 0xb4, 0xf7, 0xe9, 0x3e, 0x9a, 0x64, 0xde, 0x41,
    0x56, 0xeb, 0x4d, 0xdd, 0x0a, 0x86, 0xd0, 0x2e, 0xfa, 0x66, 0xb7, 0xaf,
    0xbc, 0x22, 0x8e, 0x9a, 0x29, 0x56, 0x63, 0xc1, 0x43, 0x9a, 0x27, 0x19,
    0xcc, 0x34, 0xa5, 0x64, 0x0d, 0x8f, 0x8b, 0xc9, 0xc4, 0xc9, 0x5f, 0x57,
    0x09, 0xa9, 0x89, 0x77, 0x17, 0x9e, 0x16, 0xcf, 0xf1, 0x17, 0x16, 0x6b,
    0x5c, 0x1f, 0x54, 0x48, 0x5b, 0x09, 0x0c, 0x28, 0xce, 0xd6, 0xa9, 0xb6,
    0x32, 0x66, 0xba, 0xcf, 0x3b, 0xbf, 0x39, 0xf1, 0x05, 0xb7, 0x80, 0x17,
    0xb6, 0xe0, 0x54, 0x78, 0xad, 0x62, 0x41, 0x68, 0x64, 0x5d, 0xf7, 0xf4,
    0xf9, 0x7a, 0xc8, 0xa8, 0x0f, 0x09, 0x67, 0x52, 0x27, 0x05, 0x45, 0x97,
    0x80, 0x56, 0x75, 0xed, 0x94, 0x5c, 0x89, 0x4b, 0x29, 0xc3, 0x47, 0xbb,
    0xf4, 0x7e, 0xbb, 0x97, 0x3d, 0xc6, 0xdd, 0xcd, 0xa3, 0xee, 0x46, 0xb4,
    0x6f, 0xad, 0x8f, 0x8b, 0x66, 0x42, 0x10, 0x51, 0x57, 0x32, 0x4b, 0xf5,
    0x6d, 0x39, 0x7c, 0xdb, 0x0d, 0x0b, 0x0b, 0x46, 0x80, 0xe0, 0x8c, 0xae,
    0xe8, 0xc9, 0x66, 0x47, 0x78, 0xee, 0x9c, 0xd9, 0xcf, 0xb7, 0x27, 0x99,
    0x4a, 0x5f, 0xc2, 0x69, 0x41, 0x49, 0xc5, 0x52, 0xae, 0x9c, 0x3c, 0xb4,
    0x47, 0x81, 0x9f, 0xee, 0x51, 0xee, 0xe1, 0x6e, 0xd8, 0xcb, 0x08, 0x2e,
};

// One non-IDR slice NAL (nal_ref_idc = 2, type = 1). The muxer does not parse
// the payload, it only rewrites the start code into a length.
const unsigned char kDeltaAccessUnit[] = {
    0x00, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x00, 0x03,
    0x00, 0x00, 0x03, 0x00, 0x80,
};

// Complete 64x64 solid-color VP9 key frames produced by libvpx: profile 0
// (4:2:0) and profile 1 (4:4:4). The recorder derives vpcC from the pixel
// format it was told, and FFmpeg's MP4 demuxer needs the first sample to be
// decodable to learn the same pixel format back.
const uint8_t kVp9Key420[] = {
    0x82, 0x49, 0x83, 0x42, 0x00, 0x03, 0xf0, 0x03, 0xf6, 0x00, 0x38,
    0x24, 0x1c, 0x18, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x41, 0x00,
};
const uint8_t kVp9Key444[] = {
    0xa2, 0x49, 0x83, 0x42, 0x00, 0x00, 0x7e, 0x00, 0x7e, 0xc0, 0x07,
    0x04, 0x83, 0x83, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x41, 0x00,
};
// The matching inter pictures. FFmpeg's VP9 parser reads the key-frame flag
// from the uncompressed header, so a delta has to be a real inter frame; a
// key frame payload sent as non-key would still demux as a key.
const uint8_t kVp9Delta420[] = {
    0x86, 0x00, 0x40, 0x92, 0x9c, 0x00, 0x54, 0x60, 0x00, 0x03, 0x20, 0x00,
    0x00, 0x54, 0x70,
};
const uint8_t kVp9Delta444[] = {
    0xa6, 0x00, 0x40, 0x92, 0x9c, 0x00, 0x54, 0x60, 0x00, 0x03, 0x20, 0x00,
    0x00, 0x54, 0x70,
};

struct StreamInfo {
    int64_t first_dts = -1;
    std::vector<double> sample_ms;
    int64_t frames = 0;
    int64_t keyframes = 0;
    // Container and track duration, both in seconds, read from the demuxer
    // (mvhd and mdhd respectively after libavformat's parsing).
    double container_seconds = 0.0;
    double track_seconds = 0.0;
};

bool inspect(const std::string& path, StreamInfo* info, std::string* error) {
    AVFormatContext* format = nullptr;
    if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0 || !format) {
        *error = "could not reopen " + path;
        return false;
    }
    if (avformat_find_stream_info(format, nullptr) < 0 || format->nb_streams == 0) {
        avformat_close_input(&format);
        *error = "could not read the stream info of " + path;
        return false;
    }
    AVStream* stream = format->streams[0];
    if (stream->duration == AV_NOPTS_VALUE) {
        avformat_close_input(&format);
        *error = "the track in " + path + " has no duration";
        return false;
    }
    info->container_seconds = format->duration == AV_NOPTS_VALUE
                                  ? 0.0
                                  : static_cast<double>(format->duration) / AV_TIME_BASE;
    info->track_seconds = static_cast<double>(stream->duration) * av_q2d(stream->time_base);
    AVPacket* packet = av_packet_alloc();
    while (av_read_frame(format, packet) >= 0) {
        if (packet->stream_index == stream->index) {
            if (packet->dts != AV_NOPTS_VALUE) {
                if (info->first_dts < 0) {
                    info->first_dts = packet->dts;
                }
                info->sample_ms.push_back(static_cast<double>(packet->dts) *
                                          av_q2d(stream->time_base) * 1000.0);
            }
            ++info->frames;
            if ((packet->flags & AV_PKT_FLAG_KEY) != 0) {
                ++info->keyframes;
            }
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&format);
    return info->frames > 0;
}

// FFmpeg's MP4 demuxer ignores the profile and chroma fields of vpcC, so read
// the sample entry the muxer wrote instead. A 4:4:4 VP9 sample description has
// profile 1 and subsampling 3 (ISO/IEC 14496-12 VPCodecConfigurationRecord).
bool vp9_config(const std::string& path, int* profile, int* subsampling) {
    std::FILE* file = nullptr;
    if (fopen_s(&file, path.c_str(), "rb") != 0 || !file) return false;
    std::fseek(file, 0, SEEK_END);
    const long size = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    std::vector<uint8_t> bytes(size > 0 ? static_cast<size_t>(size) : 0);
    const bool read = !bytes.empty() &&
        std::fread(bytes.data(), 1, bytes.size(), file) == bytes.size();
    std::fclose(file);
    if (!read) return false;
    for (size_t i = 4; i + 11 < bytes.size(); ++i) {
        if (std::memcmp(bytes.data() + i, "vpcC", 4) != 0) continue;
        // version(1) + flags(3), profile, level, bitDepth|subsampling|range.
        *profile = bytes[i + 8];
        *subsampling = (bytes[i + 10] >> 1) & 3;
        return true;
    }
    return false;
}

struct Write {
    uint64_t pts_ms;
    bool keyframe;
    uint32_t width;
    uint32_t height;
    std::vector<uint8_t> bytes;
    const char* what;
};

// A segment that opened on a key frame must start at zero, carry the key
// frame flag on exactly the key pictures, and describe the same span in the
// container and the track.
bool check_segment(const std::string& path, chast::VideoCodec codec,
                   const std::vector<uint64_t>& expected_pts,
                   uint64_t expected_keyframes) {
    StreamInfo info;
    std::string error;
    if (!inspect(path, &info, &error)) {
        std::fprintf(stderr, "FAIL %s\n", error.c_str());
        return false;
    }
    uint64_t samples = 0;
    uint64_t keyframes = 0;
    if (!chast_tools::Mp4Recorder::verify(path, codec, &samples, &keyframes, &error)) {
        std::fprintf(stderr, "FAIL %s: %s\n", path.c_str(), error.c_str());
        return false;
    }
    if (info.frames < 0 || samples != static_cast<uint64_t>(info.frames) ||
        samples != expected_pts.size()) {
        std::fprintf(stderr,
                     "FAIL %s: verify counted %llu samples, demuxer %lld, expected %zu\n",
                     path.c_str(), static_cast<unsigned long long>(samples),
                     static_cast<long long>(info.frames), expected_pts.size());
        return false;
    }
    if (info.first_dts != 0) {
        std::fprintf(stderr, "FAIL %s: first sample dts is %lld, not zero\n",
                     path.c_str(), static_cast<long long>(info.first_dts));
        return false;
    }
    for (size_t i = 0; i < expected_pts.size() && i < info.sample_ms.size(); ++i) {
        const double want = static_cast<double>(expected_pts[i]);
        if (info.sample_ms[i] < want - 1.0 || info.sample_ms[i] > want + 1.0) {
            std::fprintf(stderr, "FAIL %s: sample %zu is at %.1f ms, expected %.1f\n",
                         path.c_str(), i, info.sample_ms[i], want);
            return false;
        }
    }
    if (keyframes != expected_keyframes || info.keyframes != static_cast<int64_t>(expected_keyframes)) {
        std::fprintf(stderr, "FAIL %s: %llu/%lld key frames, expected %llu\n",
                     path.c_str(), static_cast<unsigned long long>(keyframes),
                     static_cast<long long>(info.keyframes),
                     static_cast<unsigned long long>(expected_keyframes));
        return false;
    }
    const double span = static_cast<double>(expected_pts.back()) / 1000.0;
    if (info.track_seconds + 0.002 < span || info.container_seconds + 0.002 < span) {
        std::fprintf(stderr,
                     "FAIL %s: durations track=%.3fs container=%.3fs, expected %.3fs\n",
                     path.c_str(), info.track_seconds, info.container_seconds, span);
        return false;
    }
    if (info.container_seconds - info.track_seconds > 0.010 ||
        info.track_seconds - info.container_seconds > 0.010) {
        std::fprintf(stderr, "FAIL %s: container duration %.3fs disagrees with track %.3fs\n",
                     path.c_str(), info.container_seconds, info.track_seconds);
        return false;
    }
    std::printf("ok   %s: %llu samples from dts 0, %llu key frames, %.3fs\n", path.c_str(),
                static_cast<unsigned long long>(samples),
                static_cast<unsigned long long>(keyframes), info.track_seconds);
    return true;
}

}  // namespace

bool check_host_recorder() {
    using namespace chast;
    namespace fs = std::filesystem;
    using namespace std::chrono_literals;
    const auto folder = fs::absolute("host-recording-test-" + std::to_string(GetCurrentProcessId()) +
                                     "-" + std::to_string(GetTickCount64()));
    std::mutex mutex;
    std::condition_variable wake;
    bool started = false, resume = false;
    std::vector<std::string> saved, finalized, errors;
    std::vector<HostRecordingSegment> finalized_metadata;
    HostRecordingOptions options{true, folder.string(), [&](const std::string& line) {
        std::unique_lock lock(mutex);
        const auto found = line.find(": saved ");
        if (found != std::string::npos) saved.push_back(line.substr(found + 8));
        if (line.find("ERROR:") != std::string::npos) errors.push_back(line);
        if (!started && line.find(": started ") != std::string::npos) {
            started = true; wake.notify_one();
            wake.wait_for(lock, 10s, [&] { return resume; });
        }
    }, [&](const HostRecordingSegment& segment) {
        finalized.push_back(segment.path);
        finalized_metadata.push_back(segment);
    }};
    const std::vector<uint8_t> key(std::begin(kKeyAccessUnit), std::end(kKeyAccessUnit));
    const std::vector<uint8_t> delta(std::begin(kDeltaAccessUnit), std::end(kDeltaAccessUnit));
    StreamRecorder recorder(options, L"display:test");
    recorder.submit(VideoCodec::H264, 2560, 1440, 1, {{key, 1000, true, true}});
    {
        std::unique_lock lock(mutex);
        if (!wake.wait_for(lock, 5s, [&] { return started; })) return false;
    }
    // A blocked writer cannot stall the publisher. Saturating its bounded
    // queue discards dependent deltas; the next IDR must start another MP4.
    const auto begin = std::chrono::steady_clock::now();
    for (uint64_t i = 0; i < 130; ++i)
        recorder.submit(VideoCodec::H264, 2560, 1440, 1, {{delta, 1033 + i * 33, false, false}});
    const bool requested_idr = recorder.needs_keyframe(5500);
    recorder.submit(VideoCodec::H264, 2560, 1440, 1, {{key, 6000, true, true}});
    recorder.submit(VideoCodec::H264, 2560, 1440, 1, {{delta, 6033, false, false}});
    // A new encoder with identical codec and dimensions still has a different
    // generation; its first frame must not reuse the previous sample entry.
    recorder.submit(VideoCodec::H264, 2560, 1440, 2, {{key, 7000, true, true}});
    const bool bounded = std::chrono::steady_clock::now() - begin < 1s;
    const bool periodic = recorder.needs_keyframe(7000 + 10 * 60 * 1000);
    // Infinite P frames: recording alone must not create periodic IDRs.
    // A new segment is a separate demand for an independently playable file.
    const bool no_periodic_idr = !recorder.needs_keyframe(7000 + 8000) &&
                                !recorder.needs_keyframe(7000 + 10 * 60 * 1000 - 1);
    if (recorder.cleanup_status().complete() || recorder.cleanup_status().worker_joined) return false;
    recorder.submit(VideoCodec::H264, 2560, 1440, 2, {{key, 607000, true, true}});
    {
        std::lock_guard lock(mutex); resume = true;
    }
    wake.notify_one();
    recorder.finish(608000);
    if (!recorder.cleanup_status().complete()) return false;
    if (!requested_idr || !bounded || !periodic || !no_periodic_idr ||
        !errors.empty() || saved.size() != 4 || finalized != saved ||
        finalized_metadata.size() != saved.size()) return false;
    for (const HostRecordingSegment& segment : finalized_metadata) {
        if (segment.started_at_ms == 0 || segment.duration_ms == 0) return false;
    }
    if (!check_segment(saved[0], VideoCodec::H264, {0}, 1) ||
        !check_segment(saved[1], VideoCodec::H264, {0, 33}, 1) ||
        !check_segment(saved[2], VideoCodec::H264, {0}, 1) ||
        !check_segment(saved[3], VideoCodec::H264, {0}, 1)) return false;
    StreamInfo still;
    std::string error;
    if (!inspect(saved.back(), &still, &error) || still.track_seconds < 0.999) return false;
    // The same label and output root must allocate another directory, never
    // replace the first recording when a viewer reconnects.
    StreamRecorder reconnect(options, L"display:test");
    reconnect.submit(VideoCodec::H264, 2560, 1440, 1, {{key, 100, true, true}});
    reconnect.finish(200);
    if (saved.size() != 5 || finalized != saved ||
        fs::path(saved[0]).parent_path() == fs::path(saved[4]).parent_path()) return false;
    // A file in place of the output directory is a real I/O failure. It must
    // report an error, then stop requesting frames from the video source.
    options.directory = saved[0];
    StreamRecorder broken(options, L"display:test");
    broken.submit(VideoCodec::H264, 2560, 1440, 1, {{key, 100, true, true}});
    broken.finish(200);
    if (broken.cleanup_status().complete() || !broken.cleanup_status().worker_joined ||
        !broken.cleanup_status().writer_failed || broken.cleanup_status().error.empty()) return false;
    if (errors.size() != 1 || broken.needs_keyframe(999999) || finalized != saved) return false;
    std::string callback_path;
    bool callback_saw_complete_file = false;
    HostRecordingOptions callback_failure{true, (folder / "callback-failure").string(), {},
        [&](const HostRecordingSegment& segment) {
            callback_path = segment.path;
            StreamInfo complete;
            std::string callback_error;
            callback_saw_complete_file = inspect(segment.path, &complete, &callback_error);
            throw std::runtime_error("simulated durable queue failure");
        }};
    StreamRecorder queue_failure(callback_failure, L"display:test");
    queue_failure.submit(VideoCodec::H264, 2560, 1440, 1, {{key, 100, true, true}});
    queue_failure.finish(200);
    if (queue_failure.cleanup_status().complete() || !queue_failure.cleanup_status().worker_joined ||
        !queue_failure.cleanup_status().publication_failed || queue_failure.cleanup_status().error.empty()) return false;
    if (!callback_saw_complete_file || callback_path.empty() ||
        !fs::is_regular_file(fs::path(callback_path))) return false;

    // The production callback must propagate a real failed queue write even
    // when no logger exists; a sealed MP4 alone is not an archive handoff.
    const auto blocked_queue = folder / "blocked-archive-queue";
    { std::ofstream occupied(blocked_queue); occupied << "not a directory"; }
    HostSettings queue_settings;
    queue_settings.record_incoming = queue_settings.upload_recordings = true;
    queue_settings.record_directory = (folder / "real-queue-failure-recording").string();
    queue_settings.recording_upload_queue = blocked_queue.string();
    StreamRecorder durable_failure(make_host_recording_options(queue_settings), L"display:queue-failure");
    durable_failure.submit(VideoCodec::H264, 2560, 1440, 1, {{key, 100, true, true}});
    durable_failure.finish(200);
    const auto durable_result = durable_failure.cleanup_status();
    if (durable_result.complete() || !durable_result.worker_joined || !durable_result.publication_failed ||
        durable_result.error.empty()) return false;

    std::mutex progressive_mutex;
    std::condition_variable progressive_wake;
    std::vector<std::string> progressive_segments;
    HostRecordingOptions progressive_options{true, (folder / "progressive").string(), {},
        [&](const HostRecordingSegment& segment) {
            std::lock_guard lock(progressive_mutex);
            progressive_segments.push_back(segment.path);
            progressive_wake.notify_one();
        }};
    StreamRecorder progressive(progressive_options, L"display:progressive");
    progressive.submit(VideoCodec::Vp9, 16, 16, 1,
        {{std::vector<uint8_t>(std::begin(kVp9Key420), std::end(kVp9Key420)), 1000, true, true}},
        VideoChroma::Yuv420);
    progressive.submit(VideoCodec::Vp9, 16, 16, 1,
        {{std::vector<uint8_t>(std::begin(kVp9Key444), std::end(kVp9Key444)), 1033, true, true}},
        VideoChroma::Yuv444);
    {
        std::unique_lock lock(progressive_mutex);
        if (!progressive_wake.wait_for(lock, 5s, [&] { return progressive_segments.size() == 1; }))
            return false;
    }
    progressive.finish(1066);
    if (progressive_segments.size() != 2 ||
        !check_segment(progressive_segments[0], VideoCodec::Vp9, {0}, 1) ||
        !check_segment(progressive_segments[1], VideoCodec::Vp9, {0}, 1)) return false;

    const std::string archive_queue = (folder / "archive-queue").string();
    std::vector<HostRecordingSegment> archive_tasks;
    std::vector<std::string> archive_errors;
    HostRecordingOptions archive_options{true, (folder / "archive-recordings").string(), {},
        [&](const HostRecordingSegment& segment) {
            std::string queue_error;
            if (!enqueue_host_recording_upload(archive_queue, segment, &queue_error)) {
                archive_errors.push_back(queue_error);
                return;
            }
            archive_tasks.push_back(segment);
        }};
    StreamRecorder archive_recorder(archive_options, L"display:archive");
    archive_recorder.submit(VideoCodec::H264, 2560, 1440, 1,
                            {{key, 1000, true, true}});
    archive_recorder.submit(VideoCodec::H264, 2560, 1440, 1,
                            {{delta, 1033, false, false}});
    archive_recorder.finish(1066);
    size_t archive_manifest_count = 0;
    if (fs::is_directory(archive_queue)) {
        for (const auto& entry : fs::directory_iterator(archive_queue)) {
            if (entry.is_regular_file() && entry.path().extension() == L".json") {
                ++archive_manifest_count;
            }
        }
    }
    if (!archive_errors.empty() || archive_tasks.size() != 1 ||
        archive_manifest_count != 1 || archive_tasks[0].started_at_ms == 0 ||
        archive_tasks[0].duration_ms != 66 ||
        !fs::is_regular_file(fs::path(archive_tasks[0].path))) {
        std::fprintf(stderr, "FAIL a finalized MP4 did not become a durable timed upload task\n");
        return false;
    }
    fs::remove_all(folder);
    std::puts("ok   async host recording: bounded backlog, IDR recovery, rebuild, rotation, still duration, reconnect and I/O failure");
    return true;
}

int main() {
    // libavformat probes the stream by decoding the first sample, and the
    // fixture's IDR is deliberately truncated; its decode errors are expected
    // and would drown the test's own result lines.
    av_log_set_level(AV_LOG_QUIET);
    const std::string base = "mp4_recorder_test.mp4";
    const std::string second = "mp4_recorder_test-2.mp4";
    std::remove(base.c_str());
    std::remove(second.c_str());

    chast_tools::Mp4Recorder recorder;
    std::string error;
    if (!recorder.open(base, chast::VideoCodec::H264, 2560, 1440, &error)) {
        std::fprintf(stderr, "FAIL the recorder refused the fixture: %s\n", error.c_str());
        return 1;
    }

    const std::vector<uint8_t> key(std::begin(kKeyAccessUnit), std::end(kKeyAccessUnit));
    const std::vector<uint8_t> delta(std::begin(kDeltaAccessUnit), std::end(kDeltaAccessUnit));

    namespace fs = std::filesystem;
    const fs::path exclusive_dir =
        "chast-mp4-exclusive-" + std::to_string(GetCurrentProcessId()) + "-" +
        std::to_string(GetTickCount64());
    if (!fs::create_directory(exclusive_dir)) {
        std::fprintf(stderr, "FAIL could not create the isolated exclusive-path test directory\n");
        return 1;
    }
    const std::string shared_path = (exclusive_dir / "shared.mp4").string();
    {
        std::ofstream original(shared_path, std::ios::binary);
        original << "preserve-existing-recording";
        if (!original) return 1;
    }

    chast_tools::Mp4Recorder concurrent_a;
    chast_tools::Mp4Recorder concurrent_b;
    if (!concurrent_a.open(shared_path, chast::VideoCodec::H264, 2560, 1440, &error) ||
        !concurrent_b.open(shared_path, chast::VideoCodec::H264, 2560, 1440, &error)) {
        std::fprintf(stderr, "FAIL concurrent recorders could not open: %s\n", error.c_str());
        return 1;
    }
    chast::FrameHeader concurrent_header;
    concurrent_header.codec = chast::VideoCodec::H264;
    concurrent_header.width = 2560;
    concurrent_header.height = 1440;
    concurrent_header.keyframe = true;
    concurrent_header.pts_ms = 1000;
    std::barrier first_start(3);
    std::thread first_a([&] {
        first_start.arrive_and_wait();
        concurrent_a.write(concurrent_header, key.data(), key.size());
    });
    std::thread first_b([&] {
        first_start.arrive_and_wait();
        concurrent_b.write(concurrent_header, key.data(), key.size());
    });
    first_start.arrive_and_wait();
    first_a.join();
    first_b.join();

    auto rollover_header = concurrent_header;
    rollover_header.width = 1280;
    rollover_header.height = 720;
    rollover_header.pts_ms = 1033;
    std::barrier rollover_start(3);
    std::thread rollover_a([&] {
        rollover_start.arrive_and_wait();
        concurrent_a.write(rollover_header, key.data(), key.size());
    });
    std::thread rollover_b([&] {
        rollover_start.arrive_and_wait();
        concurrent_b.write(rollover_header, key.data(), key.size());
    });
    rollover_start.arrive_and_wait();
    rollover_a.join();
    rollover_b.join();
    concurrent_a.close();
    concurrent_b.close();

    const auto& paths_a = concurrent_a.segments();
    const auto& paths_b = concurrent_b.segments();
    bool paths_unique = paths_a.size() == 2 && paths_b.size() == 2;
    for (const std::string& path_a : paths_a) {
        for (const std::string& path_b : paths_b) {
            paths_unique = paths_unique && path_a != path_b;
        }
    }
    std::string original_contents;
    {
        std::ifstream original(shared_path, std::ios::binary);
        original_contents.assign(std::istreambuf_iterator<char>(original),
                                 std::istreambuf_iterator<char>());
    }
    if (concurrent_a.failed() || concurrent_b.failed() || !paths_unique ||
        original_contents != "preserve-existing-recording") {
        std::fprintf(stderr, "FAIL concurrent recordings collided or changed the existing file\n");
        return 1;
    }
    for (const std::string& path : paths_a) {
        if (!check_segment(path, chast::VideoCodec::H264, {0}, 1)) return 1;
    }
    for (const std::string& path : paths_b) {
        if (!check_segment(path, chast::VideoCodec::H264, {0}, 1)) return 1;
    }
    chast_tools::Mp4Recorder no_keyframe;
    const std::string no_keyframe_path = (exclusive_dir / "no-keyframe.mp4").string();
    if (!no_keyframe.open(no_keyframe_path, chast::VideoCodec::H264, 2560, 1440, &error)) return 1;
    auto delta_header = concurrent_header;
    delta_header.keyframe = false;
    no_keyframe.write(delta_header, delta.data(), delta.size());
    no_keyframe.close();
    if (!no_keyframe.segments().empty() || fs::exists(no_keyframe_path)) {
        std::fprintf(stderr, "FAIL a recording without a key frame left an empty file\n");
        return 1;
    }
    fs::remove_all(exclusive_dir);
    std::printf("ok   concurrent MP4 recorders reserve unique segments and preserve existing files\n");

    const std::vector<Write> writes = {
        // Arrives mid-GOP: there is no configuration record yet, so the
        // recorder must skip it rather than open a segment on a delta frame.
        {4967, false, 2560, 1440, delta, "pre-key delta"},
        // The host timestamps from the start of its session; the file must
        // not inherit that origin.
        {5000, true, 2560, 1440, key, "first key frame"},
        {5033, false, 2560, 1440, delta, "delta 2"},
        {5066, false, 2560, 1440, delta, "delta 3"},
        // The resolution ladder steps down: one sample description cannot
        // describe both pictures, so this key frame opens out-2.mp4.
        {5100, true, 1280, 720, key, "second key frame"},
        {5133, false, 1280, 720, delta, "delta 4"},
    };
    for (const Write& write : writes) {
        chast::FrameHeader header;
        header.pts_ms = write.pts_ms;
        header.width = write.width;
        header.height = write.height;
        header.codec = chast::VideoCodec::H264;
        header.keyframe = write.keyframe;
        recorder.write(header, write.bytes.data(), write.bytes.size());
        if (recorder.failed()) {
            std::fprintf(stderr, "FAIL while writing the %s: %s\n", write.what,
                         recorder.error().c_str());
            return 1;
        }
        if (std::string(write.what) == "second key frame" && recorder.completed_segments().size() != 1) {
            std::fprintf(stderr, "FAIL the first segment was not complete at rollover\n");
            return 1;
        }
        if (std::string(write.what) == "second key frame" &&
            (recorder.completed_segment_info().size() != 1 ||
             recorder.completed_segment_info()[0].start_pts_ms != 5000 ||
             recorder.completed_segment_info()[0].duration_ms != 100)) {
            std::fprintf(stderr, "FAIL the first segment timing metadata is incorrect\n");
            return 1;
        }
    }
    recorder.close();

    if (recorder.skipped() != 1) {
        std::fprintf(stderr, "FAIL %llu pre-key frames skipped, expected 1\n",
                     static_cast<unsigned long long>(recorder.skipped()));
        return 1;
    }
    if (recorder.samples() != 5 || recorder.keyframes() != 2) {
        std::fprintf(stderr, "FAIL the recorder wrote %llu samples / %llu key frames, expected 5 / 2\n",
                     static_cast<unsigned long long>(recorder.samples()),
                     static_cast<unsigned long long>(recorder.keyframes()));
        return 1;
    }
    const std::vector<std::string>& segments = recorder.segments();
    if (segments.size() != 2 || segments[0] != base || segments[1] != second ||
        recorder.completed_segments() != segments ||
        recorder.completed_segment_info().size() != 2 ||
        recorder.completed_segment_info()[1].start_pts_ms != 5100 ||
        recorder.completed_segment_info()[1].duration_ms != 66) {
        std::fprintf(stderr, "FAIL the size change did not roll the recording over\n");
        return 1;
    }

    // Each file starts its own timeline at zero: the second segment's first
    // key frame arrived at 5100 ms on the host clock.
    if (!check_segment(base, chast::VideoCodec::H264, {0, 33, 66}, 1)) {
        return 1;
    }
    if (!check_segment(second, chast::VideoCodec::H264, {0, 33}, 1)) {
        return 1;
    }
    std::printf("ok   a picture-size change opened a second segment on its key frame\n");
    chast_tools::Mp4Recorder av1;
    const std::string av1_path = "mp4_recorder_av1_test.mp4";
    if (!av1.open(av1_path, chast::VideoCodec::Av1, 16, 16, &error)) return 1;
    chast::FrameHeader av1_header;
    av1_header.codec = chast::VideoCodec::Av1;
    av1_header.width = av1_header.height = 16;
    av1_header.keyframe = true;
    av1_header.pts_ms = 5000;
    av1.write(av1_header, kAv1AccessUnit, sizeof(kAv1AccessUnit));
    av1_header.pts_ms = 5033;
    av1.write(av1_header, kAv1AccessUnit, sizeof(kAv1AccessUnit));
    av1.close(6000);
    if (av1.failed() || !check_segment(av1_path, chast::VideoCodec::Av1, {0, 33}, 2)) {
        std::fprintf(stderr, "FAIL AV1 recording: %s\n", av1.error().c_str()); return 1;
    }
    chast_tools::Mp4Recorder changing;
    changing.open("mp4_recorder_codec_test.mp4", chast::VideoCodec::Av1, 16, 16, &error);
    changing.write(av1_header, kAv1AccessUnit, sizeof(kAv1AccessUnit));
    auto h264_header = av1_header;
    h264_header.codec = chast::VideoCodec::H264;
    h264_header.width = 2560; h264_header.height = 1440; h264_header.pts_ms += 33;
    changing.write(h264_header, key.data(), key.size());
    changing.close();
    if (changing.failed() || changing.segments().size() != 2 ||
        !check_segment(changing.segments()[0], chast::VideoCodec::Av1, {0}, 1) ||
        !check_segment(changing.segments()[1], chast::VideoCodec::H264, {0}, 1)) return 1;
    chast_tools::Mp4Recorder invalid;
    invalid.open("mp4_recorder_invalid_test.mp4", chast::VideoCodec::Av1, 16, 16, &error);
    const uint8_t truncated[] = {0x0a, 0xff};
    invalid.write(av1_header, truncated, sizeof(truncated));
    if (!invalid.failed() || invalid.error().empty()) return 1;
    // A camera joining a full-color session makes the host renegotiate VP9
    // from profile 1 to profile 0; each profile needs its own sample entry, so
    // the recording rolls over. A later 4:4:4 key frame opens a third file.
    // Samples with the new chroma before its key frame are dropped.
    chast_tools::Mp4Recorder full_color;
    const std::string full_color_path = "mp4_recorder_vp9_full_color_test.mp4";
    if (!full_color.open(full_color_path, chast::VideoCodec::Vp9, 64, 64, &error)) return 1;
    chast::FrameHeader vp9;
    vp9.codec = chast::VideoCodec::Vp9;
    vp9.width = vp9.height = 64;
    vp9.chroma = chast::VideoChroma::Yuv444;
    vp9.pts_ms = 5000;
    vp9.keyframe = true;
    full_color.write(vp9, kVp9Key444, sizeof(kVp9Key444));
    vp9.pts_ms = 5033;
    vp9.keyframe = false;
    full_color.write(vp9, kVp9Delta444, sizeof(kVp9Delta444));
    vp9.chroma = chast::VideoChroma::Yuv420;
    vp9.pts_ms = 5066;
    full_color.write(vp9, kVp9Delta420, sizeof(kVp9Delta420));
    vp9.keyframe = true;
    vp9.pts_ms = 5099;
    full_color.write(vp9, kVp9Key420, sizeof(kVp9Key420));
    vp9.keyframe = false;
    vp9.pts_ms = 5132;
    full_color.write(vp9, kVp9Delta420, sizeof(kVp9Delta420));
    vp9.chroma = chast::VideoChroma::Yuv444;
    vp9.keyframe = true;
    vp9.pts_ms = 5165;
    full_color.write(vp9, kVp9Key444, sizeof(kVp9Key444));
    vp9.keyframe = false;
    vp9.pts_ms = 5198;
    full_color.write(vp9, kVp9Delta444, sizeof(kVp9Delta444));
    full_color.close(6000);
    const std::vector<std::string>& color_segments = full_color.segments();
    if (full_color.failed() || color_segments.size() != 3 || full_color.skipped() != 1) {
        std::fprintf(stderr, "FAIL VP9 chroma rollover: %s\n", full_color.error().c_str());
        return 1;
    }
    const int want_profile[] = {1, 0, 1};
    const int want_subsampling[] = {3, 0, 3};
    for (size_t i = 0; i < color_segments.size(); ++i) {
        if (!check_segment(color_segments[i], chast::VideoCodec::Vp9, {0, 33}, 1)) return 1;
        int profile = -1, subsampling = -1;
        if (!vp9_config(color_segments[i], &profile, &subsampling) ||
            profile != want_profile[i] || subsampling != want_subsampling[i]) {
            std::fprintf(stderr,
                         "FAIL %s describes VP9 profile %d/%d, expected %d/%d\n",
                         color_segments[i].c_str(), profile, subsampling,
                         want_profile[i], want_subsampling[i]);
            return 1;
        }
    }
    std::printf("ok   a VP9 chroma change opened a segment per sample description\n");
    if (!check_host_recorder()) { std::fprintf(stderr, "FAIL async host recording\n"); return 1; }
    std::printf("MP4 recorder PASSED\n");
    return 0;
}
