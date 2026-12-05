// Deterministic checks for the host-wide system-audio fan-out: every reader
// gets its own bounded queue, a short host-loop stall must not discard sound,
// a sustained stall drops only audio older than 500 ms, and packet overflow is
// reported separately from stale-age eviction.

#include <chrono>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "host/shared_loopback.h"

namespace {

int failures = 0;

void check(bool condition, const char* what) {
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

uint64_t now_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

class SyntheticCapture final : public chast::ILoopbackCapture {
public:
    explicit SyntheticCapture(std::vector<uint64_t> capture_ms)
        : capture_ms_(std::move(capture_ms)) {}

    void start() override { started_ = true; }
    void stop() override { started_ = false; }
    bool take_packet(chast::EncodedAudio& packet) override {
        if (!started_ || next_ >= capture_ms_.size()) return false;
        packet.capture_ms = capture_ms_[next_];
        packet.data = {static_cast<uint8_t>(next_ & 0xFF), 0x5a};
        ++next_;
        ++stats_.packets;
        return true;
    }
    bool failed() const override { return false; }
    std::string error() const override { return {}; }
    chast::AudioInfo info() const override {
        chast::AudioInfo info;
        info.enabled = true;
        info.codec = chast::AudioCodec::Opus;
        info.sample_rate = 48000;
        info.channels = 2;
        info.frame_samples = chast::kOpusFrameSamples;
        return info;
    }
    chast::AudioCaptureStats stats() const override { return stats_; }

private:
    std::vector<uint64_t> capture_ms_;
    size_t next_ = 0;
    bool started_ = false;
    chast::AudioCaptureStats stats_;
};

void test_fanout_and_short_stall() {
    const uint64_t base = now_ms() - 200;
    chast::SharedLoopback loopback;
    std::string error;
    auto a = loopback.subscribe(
        [&](std::string*) { return std::make_unique<SyntheticCapture>(
            std::vector<uint64_t>{base, base + 20, base + 40}); },
        &error);
    auto b = loopback.subscribe(
        [&](std::string*) { return std::make_unique<SyntheticCapture>(
            std::vector<uint64_t>{base, base + 20, base + 40}); },
        &error);
    check(a != nullptr && b != nullptr, "two readers subscribe to one system-audio source");
    if (!a || !b) return;
    a->start();
    b->start();
    chast::EncodedAudio first;
    check(a->take_packet(first) && first.capture_ms == base,
          "the first reader keeps a packet produced before a short stall");
    check(b->take_packet(first) && first.capture_ms == base,
          "the second reader has an independent copy of the same packet");
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    uint64_t count = 1;
    while (a->take_packet(first)) ++count;
    check(count == 3, "the short stall drains every produced packet");
    const chast::AudioCaptureStats stats = a->stats();
    check(stats.dropped == 0 && stats.stale_dropped == 0,
          "a stall shorter than the age budget does not count as loss");
}

void test_overflow() {
    const uint64_t base = now_ms() - 450;
    std::vector<uint64_t> packets;
    for (uint64_t i = 0; i < 26; ++i) packets.push_back(base + i);
    chast::SharedLoopback loopback;
    std::string error;
    auto slow = loopback.subscribe(
        [&](std::string*) { return std::make_unique<SyntheticCapture>(packets); },
        &error);
    auto driver = loopback.subscribe(
        [&](std::string*) { return std::make_unique<SyntheticCapture>(packets); },
        &error);
    check(slow != nullptr && driver != nullptr, "a slow reader and driver subscribe");
    if (!slow || !driver) return;
    slow->start();
    driver->start();
    chast::EncodedAudio packet;
    for (size_t i = 0; i < packets.size(); ++i) {
        if (!driver->take_packet(packet)) {
            check(false, "the driver drains the synthetic source");
            return;
        }
    }
    const chast::AudioCaptureStats stats = slow->stats();
    check(stats.dropped == 1 && stats.stale_dropped == 0,
          "queue overflow is reported separately from age eviction");
}

void test_stale_age() {
    const uint64_t base = now_ms() - 800;
    chast::SharedLoopback loopback;
    std::string error;
    auto reader = loopback.subscribe(
        [&](std::string*) { return std::make_unique<SyntheticCapture>(
            std::vector<uint64_t>{base, base + 10, base + 20}); },
        &error);
    check(reader != nullptr, "the stale-age reader subscribes");
    if (!reader) return;
    reader->start();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    chast::EncodedAudio packet;
    check(!reader->take_packet(packet), "packets older than 500 ms are not replayed");
    const chast::AudioCaptureStats stale = reader->stats();
    check(stale.stale_dropped > 0 && stale.dropped == 0,
          "age eviction is reported separately from queue overflow");
}

// Controlled device recovery without WASAPI: the test can interrupt capture
// after a packet has left the device queue but before fan-out receives it.
class RecoveringCapture final : public chast::ILoopbackCapture {
public:
    void start() override { active = true; ++starts; }
    void stop() override { active = false; ++stops; }
    void push(uint8_t marker, uint64_t timestamp = now_ms()) {
        chast::EncodedAudio packet;
        packet.data = {marker};
        packet.capture_ms = timestamp;
        packet.capture_generation = generation.load();
        packets.push_back(std::move(packet));
    }
    void interrupt() {
        packets.clear();
        ++generation;
    }
    bool take_packet(chast::EncodedAudio& packet) override {
        ++polls;
        if (before_take) {
            auto callback = std::move(before_take);
            before_take = nullptr;
            callback();
        }
        if (!active || packets.empty()) return false;
        packet = std::move(packets.front());
        packets.pop_front();
        if (after_take) {
            auto callback = std::move(after_take);
            after_take = nullptr;
            callback();
        }
        return true;
    }
    uint64_t capture_generation() const override { return generation.load(); }
    bool failed() const override { return false; }
    std::string error() const override { return {}; }
    chast::AudioInfo info() const override {
        chast::AudioInfo result;
        result.enabled = true;
        result.codec = chast::AudioCodec::Opus;
        result.sample_rate = 48000;
        result.channels = 2;
        result.frame_samples = chast::kOpusFrameSamples;
        return result;
    }
    chast::AudioCaptureStats stats() const override { return {}; }
    unsigned starts = 0, stops = 0, polls = 0;
    std::function<void()> before_take, after_take;
private:
    std::atomic<uint64_t> generation{0};
    std::deque<chast::EncodedAudio> packets;
    bool active = false;
};

bool has_marker(chast::ILoopbackCapture& reader, uint8_t marker, uint64_t generation) {
    chast::EncodedAudio packet;
    return reader.take_packet(packet) && packet.data == std::vector<uint8_t>{marker} &&
           packet.capture_generation == generation;
}

void test_recovery_fanout() {
    chast::SharedLoopback loopback;
    RecoveringCapture* device = nullptr;
    unsigned factories = 0;
    const auto factory = [&](std::string*) {
        ++factories;
        auto capture = std::make_unique<RecoveringCapture>();
        device = capture.get();
        return capture;
    };
    std::string error;
    auto slow = loopback.subscribe(factory, &error);
    auto fast = loopback.subscribe(factory, &error);
    check(slow && fast && factories == 1, "recovery readers share one capture instance");
    if (!slow || !fast) return;
    slow->start();
    fast->start();
    device->push(1);
    device->push(2);
    check(has_marker(*fast, 1, 0) && has_marker(*fast, 2, 0),
          "fast reader primes the slow reader's private queue");
    device->interrupt();
    chast::EncodedAudio packet;
    check(!slow->take_packet(packet) && !fast->take_packet(packet),
          "a boundary clears every private queue before any new capture packet");
    check(slow->capture_generation() == 1 && fast->capture_generation() == 1,
          "reader generation follows the underlying device");
    auto slow_stats = slow->stats();
    check(slow_stats.dropped == 2 && slow_stats.stale_dropped == 0 && fast->stats().dropped == 0,
          "boundary loss is attributed only to the reader with queued packets");
    device->push(3);
    check(has_marker(*slow, 3, 1) && has_marker(*fast, 3, 1),
          "both readers resume from the same new-generation packet");
    slow->stop();
    device->push(4);
    check(has_marker(*fast, 4, 1) && !slow->take_packet(packet),
          "stopping one recovered reader preserves the active sibling");
    slow->start();
    device->push(5);
    check(has_marker(*slow, 5, 1) && has_marker(*fast, 5, 1),
          "a restarted reader receives only packets distributed while active");
    check(device->starts == 1 && device->stops == 0 && fast->info().enabled &&
              fast->info().codec == chast::AudioCodec::Opus,
          "recovery and reader restart do not reopen or renegotiate the source");
}

void test_boundary_during_take(bool before_pop) {
    chast::SharedLoopback loopback;
    RecoveringCapture* device = nullptr;
    const auto factory = [&](std::string*) {
        auto capture = std::make_unique<RecoveringCapture>();
        device = capture.get();
        return capture;
    };
    std::string error;
    auto slow = loopback.subscribe(factory, &error);
    auto fast = loopback.subscribe(factory, &error);
    check(slow && fast, "in-flight boundary readers subscribe");
    if (!slow || !fast) return;
    slow->start();
    fast->start();
    device->push(1);
    check(has_marker(*fast, 1, 0), "in-flight boundary starts with one slow-reader packet");
    device->push(2);
    auto interrupt = [&] {
        device->interrupt();
        device->push(3);
    };
    if (before_pop) device->before_take = interrupt;
    else device->after_take = interrupt;
    check(has_marker(*fast, 3, 1) && has_marker(*slow, 3, 1),
          before_pop ? "boundary during source take preserves a newly captured packet"
                     : "boundary during source take rejects the retired packet and drains fresh audio");
    const uint64_t raced_packet = before_pop ? 0 : 1;
    check(fast->stats().dropped == raced_packet && slow->stats().dropped == 1 + raced_packet &&
              fast->stats().stale_dropped == 0 && slow->stats().stale_dropped == 0,
          "only queued or raced retired packets are counted as boundary loss");
}

void test_stale_prefix_drain() {
    chast::SharedLoopback loopback;
    RecoveringCapture* device = nullptr;
    std::string error;
    auto reader = loopback.subscribe([&](std::string*) {
        auto capture = std::make_unique<RecoveringCapture>();
        device = capture.get();
        return capture;
    }, &error);
    check(reader != nullptr, "stale-prefix reader subscribes");
    if (!reader) return;
    reader->start();
    const auto old = now_ms() - 800;
    for (uint8_t marker = 1; marker <= 6; ++marker) device->push(marker, old);
    device->push(7);
    check(has_marker(*reader, 7, 0),
          "a stale prefix cannot hide fresh audio until another forwarding poll");
    check(reader->stats().stale_dropped == 6 && reader->stats().dropped == 0,
          "draining a stale prefix preserves age-loss accounting");
    device->push(8);
    check(has_marker(*reader, 8, 0), "normal delivery continues after dropping stale audio");
}

void test_bounded_obsolete_drain() {
    chast::SharedLoopback loopback;
    RecoveringCapture* device = nullptr;
    std::string error;
    auto reader = loopback.subscribe([&](std::string*) {
        auto capture = std::make_unique<RecoveringCapture>();
        device = capture.get();
        return capture;
    }, &error);
    check(reader != nullptr, "bounded-drain reader subscribes");
    if (!reader) return;
    reader->start();
    for (unsigned i = 0; i < 96; ++i) device->push(1, now_ms() - 800);
    device->push(2);
    chast::EncodedAudio packet;
    check(!reader->take_packet(packet) && device->polls > 0 && device->polls < 97,
          "an obsolete backlog yields the shared lock before draining all source packets");
    bool fresh = false;
    for (unsigned poll = 0; poll < 4 && !fresh; ++poll) fresh = has_marker(*reader, 2, 0);
    check(fresh && reader->stats().stale_dropped == 96 && reader->stats().dropped == 0,
          "bounded polls make progress to the fresh packet without changing loss accounting");
}
} // namespace

void test_audio_cleanup_observation() {
    chast::SharedLoopback pool;
    std::string error;
    auto subscribe = [&] {
        return pool.subscribe([](std::string*) {
            return std::make_unique<SyntheticCapture>(std::vector<uint64_t>{now_ms()});
        }, &error);
    };
    auto first = subscribe(), second = subscribe();
    first->start(); second->start();
    const auto first_cleanup = chast::SharedLoopback::observe_cleanup(*first);
    const auto second_cleanup = chast::SharedLoopback::observe_cleanup(*second);
    check(!first_cleanup.complete(), "active audio cannot be reported released");
    first.reset();
    check(first_cleanup.complete() && !first_cleanup.status().source_stop_required,
          "one audio subscriber retires without stopping another viewer's sound");
    chast::EncodedAudio packet;
    check(second->take_packet(packet), "the surviving audio subscriber keeps receiving packets");
    second.reset();
    check(second_cleanup.complete() && second_cleanup.status().source_thread_joined,
          "the last audio subscriber observes capture stop and destruction");
    check(first_cleanup.complete() && !first_cleanup.status().source_stop_required,
          "completed audio retirement stays completed after the shared source stops");
}

int main() {
    test_audio_cleanup_observation();
    test_fanout_and_short_stall();
    test_overflow();
    test_stale_age();
    test_recovery_fanout();
    test_boundary_during_take(false);
    test_boundary_during_take(true);
    test_stale_prefix_drain();
    test_bounded_obsolete_drain();
    if (failures) {
        std::printf("%d shared-audio check(s) failed\n", failures);
        return 1;
    }
    std::printf("all shared-audio checks passed\n");
    return 0;
}
