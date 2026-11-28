#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace chast::audio_capture_timing {

// WASAPI supplies the first frame's QPC position in 100 ns units, not raw
// counter ticks. Translate by a nearby QPC/steady-clock pair so the two
// clocks need not share an epoch. Do not restamp old packets as fresh audio.
inline std::optional<int64_t> capture_start_us(uint64_t packet_hns,
                                              int64_t counter_ticks,
                                              int64_t counter_frequency,
                                              int64_t steady_us) {
    constexpr int64_t hns_per_second = 10000000;
    constexpr int64_t max_value = (std::numeric_limits<int64_t>::max)();
    if (packet_hns == 0 || packet_hns > static_cast<uint64_t>(max_value) ||
        counter_ticks < 0 || counter_frequency <= 0 || steady_us < 0) return {};
    const int64_t seconds = counter_ticks / counter_frequency;
    const int64_t remainder = counter_ticks % counter_frequency;
    if (seconds > max_value / hns_per_second || remainder > max_value / hns_per_second) return {};
    const int64_t fraction = remainder * hns_per_second / counter_frequency;
    const int64_t whole = seconds * hns_per_second;
    if (whole > max_value - fraction) return {};
    const int64_t age_hns = whole + fraction - static_cast<int64_t>(packet_hns);
    // A complete captured packet cannot start in the future. Allow only a
    // small timestamp rounding/jitter margin, never an arbitrary future epoch.
    if (age_hns < -20000 || age_hns / 10 > steady_us) return {};
    if (age_hns < 0 && steady_us > max_value + age_hns / 10) return {};
    return steady_us - age_hns / 10;
}

struct CaptureSpan {
    int64_t start_us;
    int64_t end_us;
};

// swr_get_delay(..., 48000) is measured before conversion. Its queued samples
// precede the first input frame of this packet; converted PCM begins there.
inline CaptureSpan resampled_span(int64_t packet_start_us, int64_t delay_frames,
                                  size_t output_frames) {
    constexpr int64_t rate = 48000;
    const int64_t delay_us = delay_frames > 0 ? delay_frames * 1000000 / rate : 0;
    const int64_t start_us = packet_start_us > delay_us ? packet_start_us - delay_us : 0;
    const int64_t duration_us = static_cast<int64_t>((output_frames * 1000000 + rate - 1) / rate);
    return {start_us, start_us + duration_us};
}

}  // namespace chast::audio_capture_timing
