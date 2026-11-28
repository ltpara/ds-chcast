#include "audio/capture_timing.h"
#include "audio/wasapi_common.h"

#include <cstdio>
#include <vector>

extern "C" {
#include <libswresample/swresample.h>
}

int main() {
    using namespace chast::audio_capture_timing;
    int failures = 0;
    const auto check = [&](bool pass, const char* what) {
        std::printf("%s %s\n", pass ? "ok  " : "FAIL", what);
        if (!pass) ++failures;
    };
    // QPC is 3 MHz with an epoch distinct from steady_clock. A packet
    // captured 170 ms ago must retain that age when its worker finally wakes.
    const auto old = capture_start_us(998300000, 300000000, 3000000, 5000000);
    check(old == 4830000, "100 ns endpoint timestamps map through a non-10-MHz QPC");
    const auto later = capture_start_us(998400000, 300000000, 3000000, 5000000);
    check(old && later && *later - *old == 10000, "packets drained together retain their capture spacing");
    check(capture_start_us(950000000, 300000000, 3000000, 5000000) == 0,
          "old capture is not restamped as fresh processing time");
    check(!capture_start_us(1005000000, 300000000, 3000000, 5000000),
          "an implausibly future device timestamp is rejected");
    check(!capture_start_us(0, 300000000, 3000000, 5000000) &&
          !capture_start_us(998300000, 300000000, 0, 5000000),
          "missing timestamps and invalid clocks request a fallback");
    check(!chast::wasapi::capture_start_us(998300000, AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR),
          "WASAPI timestamp-error packets use the compatibility fallback");
    LARGE_INTEGER frequency{}, counter{};
    const bool clock_ready = QueryPerformanceFrequency(&frequency) && QueryPerformanceCounter(&counter);
    check(clock_ready, "Windows monotonic clocks are available without an audio endpoint");
    if (clock_ready) {
        const int64_t old_hns = counter.QuadPart / frequency.QuadPart * 10000000 +
            counter.QuadPart % frequency.QuadPart * 10000000 / frequency.QuadPart - 1000000;
        const int64_t before_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const auto mapped = chast::wasapi::capture_start_us(old_hns, 0);
        const int64_t after_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        check(mapped && *mapped >= before_us - 105000 && *mapped <= after_us - 95000,
              "real QPC conversion preserves an old packet's age on the steady clock");
    }
    const auto converted = resampled_span(1000000, 16, 480);
    check(converted.start_us == 999667 && converted.end_us == 1009667,
          "resampler history shifts the PCM span before the incoming packet");
    const auto partial = resampled_span(1000000, 0, 317);
    check(partial.start_us == 1000000 && partial.end_us == 1006605,
          "partial output blocks preserve a microsecond-exclusive end");
    check(resampled_span(20, 16, 480).start_us == 0,
          "startup resampler history cannot produce a negative wire timestamp");
    for (const int input_rate : {44100, 96000}) {
        SwrContext* resampler = nullptr;
        AVChannelLayout layout = AV_CHANNEL_LAYOUT_MONO;
        const int allocated = swr_alloc_set_opts2(&resampler, &layout, AV_SAMPLE_FMT_S16, 48000,
                                                   &layout, AV_SAMPLE_FMT_S16, input_rate, 0, nullptr);
        const bool ready = allocated >= 0 && resampler && swr_init(resampler) >= 0;
        check(ready, "real libswresample capture conversion opens without a device");
        if (!ready) { swr_free(&resampler); continue; }
        int64_t input_count = 0, output_count = 0;
        int64_t max_error_us = 0;
        bool continuous = true;
        for (int packet = 0; packet < 120; ++packet) {
            const int count = packet % 2 ? 317 : 1000;
            const int64_t delay = swr_get_delay(resampler, 48000);
            const std::vector<int16_t> input(count, 1000);
            std::vector<int16_t> output(4096);
            const uint8_t* source = reinterpret_cast<const uint8_t*>(input.data());
            uint8_t* destination = reinterpret_cast<uint8_t*>(output.data());
            const int converted = swr_convert(resampler, &destination, static_cast<int>(output.size()), &source, count);
            if (converted < 0) { continuous = false; break; }
            const auto span = resampled_span(1000000 + input_count * 1000000 / input_rate, delay, converted);
            const auto expected = 1000000 + output_count * 1000000 / 48000;
            const auto error_us = span.start_us > expected ? span.start_us - expected : expected - span.start_us;
            if (error_us > max_error_us) max_error_us = error_us;
            continuous = continuous && error_us <= 22;
            input_count += count;
            output_count += converted;
        }
        std::printf("     resampled %d -> 48000 Hz, maximum span error %lld us\n", input_rate,
                    static_cast<long long>(max_error_us));
        check(continuous, "resampled timestamps follow the output sample clock within one sample");
        swr_close(resampler);
        check(swr_init(resampler) >= 0 && swr_get_delay(resampler, 48000) == 0,
              "capture discontinuity resets real resampler history");
        swr_free(&resampler);
    }
    return failures ? 1 : 0;
}
