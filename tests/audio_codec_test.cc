// Opus round trips: encode a synthetic 440 Hz tone, decode it, and check the
// stream's format, timestamps and audible content. This is the only encoder
// production creates (system sound and microphone); AAC is decode-only and its
// cases here only assert that encoding it is refused. No device, no network.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "chast/audio.h"
#include "audio/capture_buffer.h"

namespace {

int failures = 0;

void check(bool condition, const char* what) {
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kRate = 48000;
constexpr uint16_t kChannels = 2;
constexpr double kToneHz = 440.0;
constexpr double kAmplitude = 0.5;
constexpr uint64_t kCaptureBaseMs = 123456;

std::vector<int16_t> make_tone(size_t frames, uint16_t channels = kChannels,
                               double amplitude = kAmplitude) {
    std::vector<int16_t> pcm(frames * channels);
    for (size_t frame = 0; frame < frames; ++frame) {
        const double sample =
            std::sin(2.0 * kPi * kToneHz * static_cast<double>(frame) / kRate);
        const auto value =
            static_cast<int16_t>(sample * amplitude * 32767.0 + 0.5);
        for (uint16_t channel = 0; channel < channels; ++channel) {
            pcm[frame * channels + channel] = value;
        }
    }
    return pcm;
}

struct Decoded {
    std::vector<int16_t> samples;
    size_t frames(uint16_t channels = kChannels) const {
        return samples.size() / channels;
    }
};

double rms(const std::vector<int16_t>& samples, size_t first_frame, size_t frames,
           uint16_t channels = kChannels) {
    double sum = 0.0;
    for (size_t frame = first_frame; frame < first_frame + frames; ++frame) {
        const double value = samples[frame * channels] / 32768.0;
        sum += value * value;
    }
    return std::sqrt(sum / static_cast<double>(frames));
}

double zero_crossing_hz(const std::vector<int16_t>& samples, size_t first_frame,
                        size_t frames, uint16_t channels = kChannels) {
    size_t crossings = 0;
    int16_t previous = samples[first_frame * channels];
    for (size_t frame = first_frame + 1; frame < first_frame + frames; ++frame) {
        const int16_t current = samples[frame * channels];
        if ((previous < 0 && current >= 0) || (previous >= 0 && current < 0)) {
            ++crossings;
        }
        previous = current;
    }
    const double seconds = static_cast<double>(frames) / kRate;
    return static_cast<double>(crossings) / (2.0 * seconds);
}

chast::AudioHeader audio_header(const chast::EncodedAudio& packet, uint16_t channels) {
    chast::AudioHeader header;
    header.pts_ms = packet.capture_ms - kCaptureBaseMs;
    header.capture_ms = packet.capture_ms;
    header.sample_rate = kRate;
    header.frame_samples = chast::kOpusFrameSamples;
    header.channels = channels;
    header.codec = chast::AudioCodec::Opus;
    return header;
}

void test_capture_discontinuity() {
    for (const uint16_t channels : {uint16_t{1}, uint16_t{2}}) {
        for (const uint64_t next_time : {kCaptureBaseMs + 15, kCaptureBaseMs + 250, kCaptureBaseMs - 20}) {
            chast::AudioEncoderConfig config;
            config.channels = channels;
            std::string error;
            auto encoder = chast::create_opus_encoder(config, &error);
            auto oracle = chast::create_opus_encoder(config, &error);
            check(encoder && oracle, "capture-boundary Opus encoders open");
            if (!encoder || !oracle) continue;
            auto warm = make_tone(480, channels);
            std::vector<chast::EncodedAudio> packets, expected;
            check(encoder->encode(warm.data(), 480, kCaptureBaseMs, packets).ok() &&
                  oracle->encode(warm.data(), 480, kCaptureBaseMs, expected).ok(),
                  "both encoders share a warm prediction state");
            const auto head = encoder->extradata();
            const std::vector<int16_t> stale(317 * channels, 20000);
            packets.clear(); expected.clear();
            check(encoder->encode(stale.data(), 317, kCaptureBaseMs + 10, packets).ok() && packets.empty(),
                  "capture leaves an unencoded partial frame");
            encoder->discard_pending();
            // The oracle never sees discarded PCM or the discard operation:
            // continuous encoding independently preserves its prediction state.
            const auto fresh = make_tone(480 * 3, channels, 0.2);
            check(encoder->encode(fresh.data(), 480 * 3, next_time, packets).ok() &&
                  oracle->encode(fresh.data(), 480 * 3, kCaptureBaseMs + 10, expected).ok(),
                  "capture resumes without renegotiating the stream");
            bool timestamps = packets.size() == 3;
            bool payloads = packets.size() == expected.size();
            for (size_t i = 0; i < packets.size(); ++i) {
                timestamps = timestamps && packets[i].capture_ms == next_time + i * 10;
                payloads = payloads && i < expected.size() && packets[i].data == expected[i].data;
            }
            check(timestamps, "short gaps, long gaps and backward boundaries restart at the new capture time");
            check(payloads, "pre-boundary partial PCM never enters resumed encoded payloads");
            check(encoder->extradata() == head, "discard preserves the announced OpusHead");
            packets.clear();
            check(encoder->flush(packets).ok() && packets.empty(), "no discarded partial frame remains for flush");
            encoder->discard_pending();
            check(!encoder->encode(fresh.data(), 480, next_time, packets).ok(), "discard cannot revive a flushed encoder");
        }
    }
    chast::AudioEncoderConfig config;
    std::string error;
    auto encoder = chast::create_opus_encoder(config, &error);
    if (!encoder) { check(false, "capture queue encoder opens"); return; }
    std::deque<chast::EncodedAudio> queue(2);
    std::mutex queue_mutex;
    std::atomic<uint64_t> dropped{7};
    std::atomic<uint64_t> generation{11};
    const auto partial = make_tone(137, config.channels);
    std::vector<chast::EncodedAudio> packets;
    check(encoder->encode(partial.data(), 137, kCaptureBaseMs, packets).ok() && packets.empty(),
          "capture queue has a pending partial frame");
    chast::discard_capture_audio(encoder.get(), queue, queue_mutex, dropped, &generation);
    check(generation == 12, "capture cleanup publishes a new queue generation");
    check(queue.empty() && dropped == 9, "capture boundary discards and counts queued old packets");
    chast::discard_capture_audio(encoder.get(), queue, queue_mutex, dropped, &generation);
    check(generation == 13, "even an empty boundary publishes a new generation");
    check(queue.empty() && dropped == 9, "repeated capture cleanup is idempotent");
    const auto fresh = make_tone(480, config.channels);
    check(encoder->encode(fresh.data(), 480, kCaptureBaseMs + 6, packets).ok() &&
              packets.size() == 1 && packets.front().capture_ms == kCaptureBaseMs + 6,
          "capture cleanup discards the encoder partial together with its queue");
    queue.emplace_back();
    chast::discard_capture_audio(nullptr, queue, queue_mutex, dropped);
    check(queue.empty() && dropped == 10, "capture cleanup also accepts an unopened encoder");
}

void test_opus_round_trip(uint16_t channels, uint32_t bitrate, const char* label) {
    chast::AudioEncoderConfig config;
    config.codec = chast::AudioCodec::Opus;
    config.sample_rate = kRate;
    config.channels = channels;
    config.bitrate = bitrate;
    std::string error;
    auto encoder = chast::create_audio_encoder(config, &error);
    check(encoder != nullptr, label);
    if (!encoder) {
        std::printf("     %s\n", error.c_str());
        return;
    }
    check(encoder->sample_rate() == kRate && encoder->channels() == channels &&
              encoder->frame_samples() == chast::kOpusFrameSamples,
          "the Opus encoder reports 10 ms frames at 48 kHz");
    check(encoder->extradata().size() == 19 &&
              std::memcmp(encoder->extradata().data(), "OpusHead", 8) == 0,
          "the Opus encoder produces an OpusHead");

    constexpr size_t kFrames = kRate * 2;
    const std::vector<int16_t> pcm = make_tone(kFrames, channels);
    std::vector<chast::EncodedAudio> packets;
    for (size_t offset = 0, chunk = 0; offset < kFrames; offset += chunk) {
        chunk = 317;
        if (offset + chunk > kFrames) {
            chunk = kFrames - offset;
        }
        const uint64_t capture_ms =
            kCaptureBaseMs + static_cast<uint64_t>(offset) * 1000 / kRate;
        chast::Error encoded =
            encoder->encode(pcm.data() + offset * channels, chunk, capture_ms, packets);
        if (!encoded.ok()) {
            check(false, "Opus encode() accepts an arbitrary block size");
            std::printf("     %s\n", encoded.to_string().c_str());
            return;
        }
    }
    check(encoder->flush(packets).ok() && !packets.empty(),
          "the Opus encoder flushes its partial frame");
    check(packets.front().capture_ms == kCaptureBaseMs,
          "the first Opus packet carries the first sample's capture time");
    bool ordered = true;
    uint64_t previous_ms = 0;
    for (const chast::EncodedAudio& packet : packets) {
        if (packet.capture_ms < previous_ms) {
            ordered = false;
        }
        previous_ms = packet.capture_ms;
    }
    check(ordered, "Opus packet timestamps are ordered");

    chast::AudioInfo info;
    info.enabled = true;
    info.codec = chast::AudioCodec::Opus;
    info.sample_rate = encoder->sample_rate();
    info.channels = encoder->channels();
    info.bitrate = encoder->bitrate();
    info.frame_samples = encoder->frame_samples();
    info.extradata = encoder->extradata();

    auto decoder = chast::create_audio_decoder(info, &error);
    check(decoder != nullptr, "the Opus decoder opens from the announced config");
    if (!decoder) {
        std::printf("     %s\n", error.c_str());
        return;
    }

    Decoded decoded;
    bool first_block_pts = false;
    bool format_ok = true;
    for (const chast::EncodedAudio& packet : packets) {
        const chast::AudioHeader header = audio_header(packet, channels);
        std::vector<chast::DecodedAudio> blocks;
        chast::Error result =
            decoder->decode(header, packet.data.data(), packet.data.size(), blocks);
        if (!result.ok()) {
            check(false, "every Opus packet decodes");
            std::printf("     %s\n", result.to_string().c_str());
            return;
        }
        for (const chast::DecodedAudio& block : blocks) {
            if (!first_block_pts) {
                check(block.pts_ms == 0,
                      "the Opus pre-skip keeps the first audible sample at zero");
                first_block_pts = true;
            }
            if (block.sample_rate != kRate || block.channels != channels) {
                format_ok = false;
            }
            decoded.samples.insert(decoded.samples.end(), block.samples.begin(),
                                   block.samples.end());
        }
    }
    check(first_block_pts, "the Opus decoder produced audio");
    check(format_ok, "the Opus blocks keep the announced format");

    const size_t frames = decoded.frames(channels);
    const long long expected = static_cast<long long>(kFrames);
    check(std::llabs(static_cast<long long>(frames) - expected) <= 2048,
          "the Opus length matches the encoded length within the pre-skip");
    if (frames < kRate / 2) {
        return;
    }
    const size_t middle_start = frames / 4;
    const size_t middle_frames = frames / 2;
    const double level = rms(decoded.samples, middle_start, middle_frames, channels);
    check(level > 0.25 && level < 0.45,
          "the decoded Opus tone keeps the expected energy");
    const double frequency =
        zero_crossing_hz(decoded.samples, middle_start, middle_frames, channels);
    check(frequency > 430.0 && frequency < 450.0,
          "the decoded Opus tone stays near 440 Hz");
    std::printf("     %zu packets, %zu frames, RMS %.3f, %.1f Hz\n", packets.size(),
                frames, level, frequency);
}

void test_opus_conceal() {
    chast::AudioEncoderConfig config;
    config.codec = chast::AudioCodec::Opus;
    config.sample_rate = kRate;
    config.channels = kChannels;
    config.bitrate = 128000;
    std::string error;
    auto encoder = chast::create_audio_encoder(config, &error);
    check(encoder != nullptr, "the Opus encoder opens for concealment");
    if (!encoder) {
        std::printf("     %s\n", error.c_str());
        return;
    }

    constexpr size_t kFrames = kRate;
    const std::vector<int16_t> pcm = make_tone(kFrames, kChannels);
    std::vector<chast::EncodedAudio> packets;
    for (size_t offset = 0; offset < kFrames; offset += chast::kOpusFrameSamples) {
        const size_t chunk = (std::min)(static_cast<size_t>(chast::kOpusFrameSamples),
                                        kFrames - offset);
        const uint64_t capture_ms =
            kCaptureBaseMs + static_cast<uint64_t>(offset) * 1000 / kRate;
        chast::Error encoded =
            encoder->encode(pcm.data() + offset * kChannels, chunk, capture_ms, packets);
        if (!encoded.ok()) {
            check(false, "the concealment packets encode");
            return;
        }
    }
    check(encoder->flush(packets).ok() && packets.size() >= 8,
          "the concealment case has a full packet run");
    if (packets.size() < 8) {
        return;
    }

    chast::AudioInfo info;
    info.enabled = true;
    info.codec = chast::AudioCodec::Opus;
    info.sample_rate = encoder->sample_rate();
    info.channels = encoder->channels();
    info.bitrate = encoder->bitrate();
    info.frame_samples = encoder->frame_samples();
    info.extradata = encoder->extradata();
    auto decoder = chast::create_audio_decoder(info, &error);
    check(decoder != nullptr, "the Opus decoder opens for concealment");
    if (!decoder) {
        std::printf("     %s\n", error.c_str());
        return;
    }

    const size_t drop = packets.size() / 2;
    const auto prime = [&](chast::IAudioDecoder& target, size_t count) {
        for (size_t index = 0; index < count; ++index) {
            std::vector<chast::DecodedAudio> blocks;
            chast::Error decoded =
                target.decode(audio_header(packets[index], kChannels),
                              packets[index].data.data(), packets[index].data.size(), blocks);
            if (!decoded.ok()) {
                return false;
            }
        }
        return true;
    };
    check(prime(*decoder, drop), "the packets before the gap decode");

    std::vector<chast::DecodedAudio> no_offset;
    check(!decoder->conceal(audio_header(packets[drop + 1], kChannels), 0, no_offset).ok(),
          "conceal refuses a zero frame offset");

    // A second decoder primed with the same packets shows which slot the lost
    // packet would have occupied, so the concealment can be compared with it.
    auto reference = chast::create_audio_decoder(info, &error);
    check(reference != nullptr, "the reference Opus decoder opens for the gap");
    if (!reference) {
        return;
    }
    std::vector<chast::DecodedAudio> expected;
    check(prime(*reference, drop) &&
              reference
                  ->decode(audio_header(packets[drop], kChannels),
                           packets[drop].data.data(), packets[drop].data.size(), expected)
                  .ok() &&
              expected.size() == 1,
          "the reference decoder produces the missing packet's slot");

    std::vector<chast::DecodedAudio> concealed;
    chast::Error conceal_result =
        decoder->conceal(audio_header(packets[drop + 1], kChannels), 1, concealed);
    check(conceal_result.ok(), "Opus concealment fills the missing packet");
    if (!conceal_result.ok()) {
        std::printf("     %s\n", conceal_result.to_string().c_str());
        return;
    }
    const bool shape_ok =
        concealed.size() == 1 &&
        concealed.front().samples.size() ==
            static_cast<size_t>(chast::kOpusFrameSamples) * kChannels &&
        concealed.front().sample_rate == kRate && concealed.front().channels == kChannels;
    check(shape_ok, "the concealed block is one 10 ms frame in the announced format");
    if (!shape_ok || expected.size() != 1) {
        return;
    }
    const chast::DecodedAudio& fill = concealed.front();
    check(fill.capture_ms == expected.front().capture_ms,
          "the concealed block carries the missing packet's capture time");
    check(fill.pts_ms == expected.front().pts_ms,
          "the concealed block occupies the missing packet's timeline slot");
    const double energy = rms(fill.samples, 0, chast::kOpusFrameSamples, kChannels);
    check(energy > 0.02, "the concealed block extrapolates the tone instead of silence");

    std::vector<chast::DecodedAudio> after;
    const bool after_ok =
        decoder
            ->decode(audio_header(packets[drop + 1], kChannels),
                     packets[drop + 1].data.data(), packets[drop + 1].data.size(), after)
            .ok();
    check(after_ok && !after.empty(), "the decoder keeps decoding after concealment");
    std::printf("     concealed RMS %.3f after %zu packets\n", energy, drop);

    auto fresh = chast::create_audio_decoder(info, &error);
    check(fresh != nullptr, "a fresh Opus decoder opens for the first-gap case");
    if (fresh) {
        std::vector<chast::DecodedAudio> none;
        check(!fresh->conceal(audio_header(packets[drop + 1], kChannels), 1, none).ok(),
              "conceal before the first decoded packet is refused");
    }
}

void test_opus() {
    test_opus_round_trip(1, 32000, "the mono Opus encoder opens at 32 kbps");
    test_capture_discontinuity();
    test_opus_round_trip(2, 128000, "the stereo Opus encoder opens at 128 kbps");

    std::string error;
    chast::AudioEncoderConfig wrong_rate;
    wrong_rate.codec = chast::AudioCodec::Opus;
    wrong_rate.sample_rate = 44100;
    check(chast::create_audio_encoder(wrong_rate, &error) == nullptr,
          "the Opus encoder refuses a rate other than 48 kHz");

    chast::AudioEncoderConfig unknown;
    unknown.codec = static_cast<chast::AudioCodec>(9);
    check(chast::create_audio_encoder(unknown, &error) == nullptr,
          "an unknown encoder codec is rejected");

    chast::AudioInfo bogus;
    bogus.codec = static_cast<chast::AudioCodec>(9);
    bogus.sample_rate = kRate;
    bogus.channels = 1;
    check(chast::create_audio_decoder(bogus, &error) == nullptr,
          "an unknown decoder codec is rejected");

    chast::AudioInfo missing;
    missing.enabled = true;
    missing.codec = chast::AudioCodec::Opus;
    missing.sample_rate = kRate;
    missing.channels = 1;
    missing.frame_samples = chast::kOpusFrameSamples;
    check(chast::create_opus_decoder(missing, &error) == nullptr,
          "the Opus decoder refuses a missing OpusHead");
}

void test_bad_config() {
    std::string error;
    chast::AudioEncoderConfig surround;
    surround.channels = 6;
    check(chast::create_audio_encoder(surround, &error) == nullptr,
          "the Opus encoder refuses surround channels");

    chast::AudioEncoderConfig aac;
    aac.codec = chast::AudioCodec::AAC;
    error.clear();
    check(chast::create_audio_encoder(aac, &error) == nullptr,
          "AAC encoding is unavailable");
    check(error.find("Opus") != std::string::npos,
          "the refusal explains that audio is encoded with Opus");

    chast::AudioInfo info;
    info.enabled = true;
    info.sample_rate = 48000;
    info.channels = 2;
    check(chast::create_aac_decoder(info, &error) == nullptr,
          "the AAC decoder refuses a missing AudioSpecificConfig");
}

void test_playout_latency() {
    const auto approx = [](double value, double want) {
        return std::fabs(value - want) < 0.01;
    };
    check(chast::audio_playout_latency_ms(0, 0, 0) < 0.0,
          "playout latency stays unset before a block is rendered");
    check(chast::audio_playout_latency_ms(1000, 0, 0) < 0.0,
          "playout latency needs a scheduled time");
    check(approx(chast::audio_playout_latency_ms(1000, 1250, 0), 250.0),
          "playout latency is scheduled minus capture in host time");
    check(approx(chast::audio_playout_latency_ms(1000, 1050, 500000), 550.0),
          "a host-minus-local offset moves the schedule into host time");
    check(approx(chast::audio_playout_latency_ms(1000, 950, 0), 0.0),
          "a slightly early schedule clamps to zero instead of a negative age");
    check(chast::audio_playout_latency_ms(1000, 500, 0) < 0.0,
          "an implausibly stale schedule is rejected");
    check(chast::audio_playout_latency_ms(1000, 12000, 0) < 0.0,
          "an implausibly distant schedule is rejected");
}

}  // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    test_opus();
    test_opus_conceal();
    test_bad_config();
    test_playout_latency();

    if (failures == 0) {
        std::printf("audio codec checks passed\n");
        return 0;
    }
    std::printf("%d audio codec check(s) failed\n", failures);
    return 1;
}
