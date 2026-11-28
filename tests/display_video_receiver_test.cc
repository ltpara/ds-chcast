#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <future>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <thread>
#include "../app/windows/viewer/viewer_engine.h"
#include "chast/quic.h"
#include "mp4_recorder.h"
#include "test_workdir.h"

using namespace chast;
using namespace chast_viewer;
using namespace std::chrono_literals;
namespace {
void check(bool ok, const char* message) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", message);
    if (!ok) throw std::runtime_error(message);
}
template<class P> bool until(P p) {
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    do { if (p()) return true; std::this_thread::sleep_for(2ms); } while (std::chrono::steady_clock::now() < deadline);
    return p();
}
struct State {
    std::mutex mutex;
    std::condition_variable cv;
    bool hold = false;
    std::atomic<unsigned> entered{0}, created{0}, destroyed{0}, wrong_thread{0};
    std::atomic<bool> fail{false}, cpu{false};
    void release() { { std::lock_guard lock(mutex); hold = false; } cv.notify_all(); }
};
struct Sink : FrameSink {
    std::atomic<unsigned> frames{0}, last_width{0};
    std::atomic<unsigned> screenshots{0};
    bool CaptureBgra(std::vector<uint8_t>&, uint32_t&, uint32_t&, std::string* error) override {
        ++screenshots; *error = "test screenshot source"; return false;
    }
    ID3D11Device* device() override { return reinterpret_cast<ID3D11Device*>(this); }
    VideoCodecMask DecodingCodecs() override { return kVideoCodecAll; }
    bool OnGpuFrame(ID3D11Texture2D*, uint32_t, uint32_t width, uint32_t, uint32_t, uint32_t, uint64_t) override {
        last_width = width; ++frames; return true;
    }
    std::string error() const override { return {}; }
};
struct Decoder : IVideoDecoder {
    DecoderConfig config;
    std::shared_ptr<State> state;
    std::thread::id owner = std::this_thread::get_id();
    UINT w = 0;
    std::string name = "test GPU boundary";
    Decoder(DecoderConfig c, std::shared_ptr<State> s) : config(std::move(c)), state(std::move(s)) { ++state->created; }
    ~Decoder() { if (owner != std::this_thread::get_id()) ++state->wrong_thread; ++state->destroyed; }
    Error decode(const uint8_t* bytes, size_t size, uint64_t pts, bool, std::vector<DecodedFrame>& out) override {
        if (owner != std::this_thread::get_id()) ++state->wrong_thread;
        ++state->entered;
        { std::unique_lock lock(state->mutex); state->cv.wait(lock, [&] { return !state->hold; }); }
        if (state->fail) return Error(Status::Unavailable, "test corrupt stream");
        if (state->cpu) { out.emplace_back(); return Error::success(); }
        if (size < 2) return Error(Status::InvalidCall, "test packet");
        w = bytes[0] | (UINT(bytes[1]) << 8);
        return config.gpu_handler({nullptr, 0, w, 480, 0, 0, pts});
    }
    Error flush(std::vector<DecodedFrame>&) override { return Error::success(); }
    bool initialized() const noexcept override { return w != 0; }
    UINT width() const noexcept override { return w; }
    UINT height() const noexcept override { return 480; }
    const std::string& implementation() const noexcept override { return name; }
};
DisplayStreamInfo description(uint32_t id, uint16_t index, uint16_t width) {
    ServerInfo info; info.width = info.source_width = width; info.height = info.source_height = 480;
    return {id, index, info};
}
bool push(DisplayVideoReceiver& receiver, uint32_t id, uint16_t width, bool idr = true, bool corrupt = false) {
    std::vector<uint8_t> bytes{static_cast<uint8_t>(width), static_cast<uint8_t>(width >> 8)};
    FrameHeader header; header.stream_id = id; header.width = width; header.height = 480;
    header.idr = header.keyframe = idr; header.payload_crc32 = crc32(bytes.data(), bytes.size());
    if (corrupt) ++header.payload_crc32;
    return receiver.Push(header, std::move(bytes));
}
void independent_workers() {
    auto a = std::make_shared<State>(), b = std::make_shared<State>();
    auto first = std::make_shared<Sink>(), second = std::make_shared<Sink>();
    DisplayVideoReceiver receiver([&](const DecoderConfig& c, std::string*) {
        return std::make_unique<Decoder>(c, c.d3d11_device == first->device() ? a : b);
    });
    // Always unblock before receiver destruction, even if an assertion throws.
    struct Release { std::shared_ptr<State> state; ~Release() { state->release(); } } release{a};
    CaptureDisplaysResult result; result.streams = {description(7, 0, 640), description(9, 1, 800)};
    std::string error;
    check(receiver.Apply(result, &error), "create two source handlers");
    check(receiver.Bind(7, first) && receiver.Bind(9, second) && !receiver.Bind(9, first),
          "each source binds an independent sink");
    check(receiver.TakeKeyframeRequests() == std::vector<uint32_t>({7, 9}) && receiver.TakeKeyframeRequests().empty(),
          "initial keyframe requests are targeted and rate limited");
    check(!push(receiver, 7, 640, false), "new decoder rejects delta pictures before IDR");
    { std::lock_guard lock(a->mutex); a->hold = true; }
    check(push(receiver, 7, 640) && until([&] { return a->entered == 1; }), "hold first decoder inside its worker");
    check(push(receiver, 9, 800) && until([&] { return second->frames == 1; }) && first->frames == 0,
          "blocked first decoder does not stop second display rendering");
    for (int i = 0; i < 100; ++i) push(receiver, 7, 640, false);
    const auto snapshot = receiver.Snapshot();
    check(snapshot[0].queued_frames <= 60 && snapshot[0].queued_bytes <= 8 * 1024 * 1024 &&
          snapshot[0].waiting_idr && snapshot[0].dropped > 0,
          "stalled worker queue is bounded and loses references only with IDR recovery");
    check(!push(receiver, 7, 640, false) && push(receiver, 9, 800, false) &&
          until([&] { return second->frames == 2; }), "overflow on one source does not invalidate another decoder");
    a->release();
    check(push(receiver, 7, 640) && until([&] { return first->frames >= 2; }), "fresh IDR recovers the stalled stream");
    check(!push(receiver, 7, 640, false, true) && !push(receiver, 7, 640, false),
          "CRC failure forces IDR before accepting further deltas");
    check(push(receiver, 7, 640) && until([&] { return first->frames >= 3; }), "CRC recovery remains source-local");

    auto changed = result.streams[0]; changed.info.width = changed.info.source_width = 320;
    check(receiver.Update(changed, &error) && !push(receiver, 7, 640) && push(receiver, 7, 320) &&
          until([&] { return first->last_width == 320; }) && b->created == 1,
          "format change rebuilds only the target decoder and rejects in-flight old dimensions");
    result.streams = {description(9, 0, 800)}; // topology renumbering preserves stream identity
    check(receiver.Apply(result, &error) && !push(receiver, 7, 320) && a->destroyed == a->created && b->created == 1,
          "unsubscribe joins removed worker while surviving renumbered stream keeps its decoder");
    result.streams.push_back(description(11, 1, 640));
    check(receiver.Apply(result, &error) && receiver.Bind(11, first) && !push(receiver, 11, 640, false) &&
          push(receiver, 11, 640) && until([&] { return first->last_width == 640; }),
          "re-added source starts with a fresh decoder and IDR");
    auto invalid = result; invalid.streams[1].stream_id = 9;
    check(!receiver.Apply(invalid, &error) && receiver.Contains(11) && receiver.Contains(9),
          "malformed replacement cannot destroy working subscriptions");
    a->cpu = true;
    check(push(receiver, 11, 640) && until([&] {
        for (const auto& item : receiver.Snapshot()) if (item.stream.stream_id == 11) return item.decode_errors != 0;
        return false;
    }), "unexpected CPU-decoded output is rejected");
    check(push(receiver, 9, 800) && until([&] { return second->frames == 3; }), "bad decoder does not end another display");
    check(until([&] { return receiver.Snapshot()[0].ready; }), "ready reports a presented frame");
    auto readback = std::make_shared<std::promise<FrameSink*>>();
    auto readback_result = readback->get_future();
    check(receiver.WithFrame(9, [readback](FrameSink* sink) { readback->set_value(sink); }) &&
          readback_result.wait_for(3s) == std::future_status::ready && readback_result.get() == second.get(),
          "readback runs on the selected source even after other sources were retired");
    const auto totals = receiver.Totals();
    check(totals.published >= 7, "counters include retired streams");
    result.streams.clear();
    check(receiver.Apply(result, &error) && receiver.empty() && a->created == a->destroyed && b->created == b->destroyed &&
          a->wrong_thread == 0 && b->wrong_thread == 0, "empty set releases all decoders on their owning workers");
    check(receiver.Totals().published == totals.published && !receiver.WithFrame(9, [](FrameSink*) {}),
          "empty selection preserves cumulative counters and rejects retired readback");
}

void screenshot_rebind() {
    auto state = std::make_shared<State>();
    auto sink = std::make_shared<Sink>();
    DisplayVideoReceiver receiver([&](const DecoderConfig& c, std::string*) { return std::make_unique<Decoder>(c, state); });
    struct Release { std::shared_ptr<State> state; ~Release() { state->release(); } } release{state};
    CaptureDisplaysResult selection; selection.streams = {description(1, 0, 640)};
    check(receiver.Apply(selection, nullptr) && receiver.Bind(1, sink) && push(receiver, 1, 640) &&
          until([&] { return receiver.Snapshot()[0].ready; }), "screenshot source has a ready picture");
    { std::lock_guard lock(state->mutex); state->hold = true; }
    check(push(receiver, 1, 640) && until([&] { return state->entered == 2; }), "hold presentation before readback");
    auto readback = std::make_shared<std::promise<FrameSink*>>(); auto result = readback->get_future();
    check(receiver.WithFrame(1, [readback](FrameSink* s) { readback->set_value(s); }) &&
          result.wait_for(10ms) == std::future_status::timeout, "readback is serialized with presentation");
    check(receiver.Bind(1, nullptr) && !receiver.Snapshot()[0].ready, "detach invalidates ready picture");
    state->release();
    check(result.wait_for(3s) == std::future_status::ready && result.get() == nullptr,
          "queued screenshot cannot read a detached output");
    check(receiver.Bind(1, sink) && !receiver.WithFrame(1, [](FrameSink*) {}), "rebind waits for a fresh picture");
}

uint16_t port() {
    const auto handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in address{}; address.sin_family = AF_INET; address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int length = sizeof(address);
    const bool ok = bind(handle, reinterpret_cast<sockaddr*>(&address), length) == 0 &&
        getsockname(handle, reinterpret_cast<sockaddr*>(&address), &length) == 0;
    closesocket(handle);
    check(ok, "allocate viewer test port");
    return ntohs(address.sin_port);
}
void engine_transport() {
    QuicServerConfig config;
    config.bind_address = "127.0.0.1"; config.port = port();
    config.authenticate = [](const ClientRequest&) {
        ClientAuthResult result; result.action = ClientAuthAction::Allow; result.permissions = kPermissionRecord; return result;
    };
    std::string error;
    auto host = QuicSession::create_server(config, &error);
    check(host != nullptr, "create real QUIC endpoint");
    auto announce = std::async(std::launch::async, [&] {
        if (!host->wait_for_client(5s).ok()) return false;
        auto info = description(0, 0, 640).info;
        info.displays = {{"left", 0, 0, 640, 480, 0, true}, {"right", 640, 0, 800, 480, 0, false}};
        return host->announce(info).ok();
    });
    auto legacy = std::make_shared<Sink>(), left = std::make_shared<Sink>(), right = std::make_shared<Sink>();
    auto a = std::make_shared<State>(), b = std::make_shared<State>(), old = std::make_shared<State>();
    ViewerEngine viewer(legacy.get(), nullptr, [&](const DecoderConfig& c, std::string*) {
        return std::make_unique<Decoder>(c, c.d3d11_device == left->device() ? a :
            c.d3d11_device == right->device() ? b : old);
    });
    struct Release { std::shared_ptr<State> state; ~Release() { state->release(); } } release{a};
    check(viewer.Start("127.0.0.1", config.port, 0, host->server_fingerprint()) && announce.get() &&
          until([&] { return viewer.Snapshot().state == ViewerState::kStreaming; }), "native engine completes real pinned QUIC handshake");
    check(!viewer.Snapshot().input_enabled, "native viewer is view-only");
    auto operation = [&](CaptureDisplaysRequest request, const std::vector<DisplayStreamInfo>& streams) {
        check(viewer.CaptureDisplays(request), "queue native subscription operation");
        CaptureDisplaysRequest received;
        check(until([&] { return host->take_capture_displays_request(received); }) &&
              received.request_id == request.request_id && received.add == request.add && received.set == request.set && received.sub == request.sub,
              "native request reaches host with ordered selection semantics");
        CaptureDisplaysResult result; result.request_id = request.request_id; result.streams = streams;
        check(host->send_capture_displays_result(result).ok() && until([&] {
            const auto state = viewer.Snapshot();
            return state.multiple_displays && state.display_subscription_request == request.request_id &&
                state.display_streams.size() == streams.size();
        }), "native engine applies complete subscription result");
    };
    std::vector<DisplayStreamInfo> streams{description(7, 0, 640), description(9, 1, 800)};
    streams[1].info.origin_x = 640;
    operation({1, {}, {}, {0, 1}}, streams);
    const auto replies = viewer.Snapshot().display_subscription_results;
    CaptureDisplaysResult topology; topology.streams = streams;
    topology.streams[1].info.origin_x = -800;
    check(host->send_capture_displays_result(topology).ok() && until([&] {
        return viewer.Snapshot().display_subscription_results > replies;
    }) && viewer.Snapshot().display_subscription_request == 1,
          "unsolicited topology updates retain the latest explicit selection acknowledgement");
    check(viewer.BindDisplay(7, left) && viewer.BindDisplay(9, right), "bind native per-source outputs");
    std::set<uint32_t> requests;
    check(until([&] { uint32_t id; while (host->take_display_keyframe_request(id)) requests.insert(id);
        return requests.count(7) && requests.count(9); }), "new output bindings request separate IDRs");
    auto send = [&](uint32_t id, uint16_t width) {
        FrameHeader header; header.stream_id = id; header.width = width; header.height = 480; header.keyframe = header.idr = true;
        const uint8_t bytes[]{static_cast<uint8_t>(width), static_cast<uint8_t>(width >> 8)};
        check(host->send_frame_nowait(header, bytes, sizeof(bytes)).ok(), "send display frame through QUIC");
    };
    { std::lock_guard lock(a->mutex); a->hold = true; }
    send(7, 640); send(9, 800);
    check(until([&] { return a->entered == 1 && right->frames == 1; }) && left->frames == 0,
          "native session continues routing another display while one decoder is blocked");
    CursorUpdate cursor; cursor.visible = true; cursor.width = cursor.height = 2; cursor.shape_id = 1;
    cursor.sprite.assign(16, 0x40); cursor.x = 25;
    check(host->send_display_cursor({9, cursor}).ok(), "send source-specific cursor while a decoder waits");
    DisplayCursorUpdate received_cursor;
    check(until([&] { return viewer.TakeDisplayCursor(received_cursor); }) && received_cursor.stream_id == 9 &&
          received_cursor.cursor.x == 25 && received_cursor.cursor.sprite == cursor.sprite,
          "native cursor routing survives blocked decode without changing source coordinates");
    a->release();
    check(until([&] { return left->frames == 1; }), "first native output resumes");
    check(viewer.FocusDisplay(9) && !viewer.FocusDisplay(999), "focus accepts only subscribed sources");
    // The engine now asks the host for the pre-encode frame of the display it
    // was focused on when the picture was requested. The test host refuses, so
    // the saved picture comes from the pinned sink and the refusal names 9.
    check(viewer.SaveScreenshot("") && viewer.FocusDisplay(7) && until([&] {
        ScreenshotRequest request;
        if (!host->take_screenshot_request(request)) return false;
        check(request.stream_id == 9, "screenshot request names the display focused when requested");
        ScreenshotResponse refusal;
        refusal.request_id = request.request_id;
        refusal.code = ScreenshotCode::Denied;
        refusal.stream_id = request.stream_id;
        refusal.reason = "the test host keeps its own picture";
        check(host->send_screenshot_response(refusal).ok(), "send screenshot refusal through QUIC");
        return true;
    }) && until([&] { return right->screenshots == 1; }) &&
          left->screenshots == 0 && legacy->screenshots == 0,
          "screenshot stays pinned to its chosen display when focus changes");
    streams.erase(streams.begin());
    operation({2, {}, {1}, {}}, streams);
    send(7, 640); send(9, 800);
    check(until([&] { return right->frames == 2; }) && left->frames == 1 && a->created == a->destroyed,
          "native unsubscribe releases the decoder and drops late removed-source video");
    operation({3, {}, {}, {}}, {});
    check(!viewer.SaveScreenshot("") && !viewer.Snapshot().focused_display,
          "empty selection has no screenshot target");
    check(!viewer.BindDisplay(9, right) && b->created == b->destroyed, "zero subscriptions remove all decoder bindings");
    // Exceed the old single-screen frame-stall deadline without media.
    const auto deadline = std::chrono::steady_clock::now() + 21s;
    while (std::chrono::steady_clock::now() < deadline && viewer.Snapshot().state == ViewerState::kStreaming)
        std::this_thread::sleep_for(50ms);
    check(viewer.Snapshot().state == ViewerState::kStreaming, "empty video selection survives the old 20-second frame timeout");
    streams = {description(11, 1, 800)};
    operation({4, {1}, {}, {}}, streams);
    check(viewer.BindDisplay(11, right), "rebind a newly subscribed source");
    check(until([&] { uint32_t id; while (host->take_display_keyframe_request(id)) if (id == 11) return true; return false; }),
          "re-added native source asks for its own keyframe");
    send(11, 800);
    check(until([&] { return right->frames == 3; }), "same native connection renders after empty-set resubscribe");
    streams.push_back(description(13, 0, 640));
    operation({5, {0}, {}, {}}, streams);
    check(viewer.BindDisplay(13, left) && viewer.FocusDisplay(11), "bind another output before focused recording");
    const auto folder = chast_test::scratch_directory("chast-display-recording");
    check(!folder.empty(), "a writable display recording directory is available");
    check(viewer.SetRecording(true, folder.string()) && viewer.FocusDisplay(13),
          "recording captures its target before focus changes");
    // SPS/PPS and the start of a real H.264 IDR from mp4_recorder_test.cc.
    // This verifies mux routing, not decoding of the truncated slice.
    const uint8_t access_unit[] = {
        0,0,0,1,9,0x10,0,0,0,1,0x27,0x64,0,0x32,0xac,0x2b,0x60,0x14,
        0,0x5a,0xd8,0x0b,0x50,0x60,0x60,0x64,0,0,3,0,4,0,0,3,0,0xf2,
        0x36,0x87,0x0c,0xb8,0,0,0,1,0x28,0xee,0x3c,0xb0,0,0,1,0x25,0x88,0x80,0x23,0xff
    };
    auto encoded = [&](uint32_t id, uint16_t width, uint64_t pts) {
        FrameHeader header; header.stream_id = id; header.width = width; header.height = 480;
        header.codec = VideoCodec::H264; header.keyframe = header.idr = true; header.pts_ms = pts;
        return host->send_frame_nowait(header, access_unit, sizeof(access_unit)).ok();
    };
    check(encoded(13, 640, 1000) && encoded(11, 800, 1000) &&
          until([&] { const auto s = viewer.Snapshot();
              return s.recording && !s.record_path.empty() && s.record_samples == 0; }),
          "recorder ignores the newly focused display and records only its pinned stream");
    // Starting recording demands an IDR; elapsed recording time alone does
    // not. Keep the stream static beyond the former eight-second cadence.
    std::this_thread::sleep_for(100ms);
    uint32_t requested_id = 0;
    while (host->take_display_keyframe_request(requested_id)) {}
    const auto recording_deadline = std::chrono::steady_clock::now() + 8500ms;
    bool unsolicited_idr = false;
    while (std::chrono::steady_clock::now() < recording_deadline) {
        while (host->take_display_keyframe_request(requested_id))
            unsolicited_idr = unsolicited_idr || requested_id == 11;
        std::this_thread::sleep_for(5ms);
    }
    check(!unsolicited_idr, "recording preserves infinite P frames without timed IDR requests");
    // The muxer retains the newest sample until the next source timestamp (or
    // close) gives it a duration. Only the previous sample is written so far.
    check(encoded(13, 640, 1033) && encoded(11, 800, 1033) &&
          until([&] { return viewer.Snapshot().record_samples == 1; }), "interleaved sources never mix MP4 samples");
    const auto record_path = viewer.Snapshot().record_path;
    streams.erase(streams.begin());
    operation({6, {}, {0}, {}}, streams);
    check(until([&] { const auto s = viewer.Snapshot(); return !s.recording &&
          s.record_samples == 2 &&
          s.record_error == "the recorded display was unsubscribed"; }),
          "unsubscribing the recorded source finalizes recording without stopping its neighbour");
    uint64_t samples = 0, keyframes = 0;
    check(chast_tools::Mp4Recorder::verify(record_path, VideoCodec::H264, &samples, &keyframes, &error) &&
          samples == 2 && keyframes == 2, "finished focused recording contains exactly two selected-source samples");
    std::filesystem::remove(record_path);
    std::filesystem::remove(folder);
    viewer.Stop();
    check(a->created == a->destroyed && b->created == b->destroyed && old->created == old->destroyed &&
          a->wrong_thread == 0 && b->wrong_thread == 0, "native shutdown joins every decoder worker before returning");
}
void display_switch_replies() {
    QuicServerConfig config;
    config.bind_address = "127.0.0.1"; config.port = port();
    config.authenticate = [](const ClientRequest&) {
        ClientAuthResult result; result.action = ClientAuthAction::Allow;
        result.permissions = 0; return result;
    };
    std::string error;
    auto host = QuicSession::create_server(config, &error);
    check(host != nullptr, "create switch-reply QUIC endpoint");
    auto announce_host = [&] {
        return std::async(std::launch::async, [&] {
            if (!host->wait_for_client(5s).ok()) return false;
            auto info = description(0, 0, 640).info;
            info.displays = {{"left", 0, 0, 640, 480, 0, true}, {"right", 640, 0, 800, 480, 0, false}};
            return host->announce(info).ok();
        });
    };
    auto announce = announce_host();
    Sink sink;
    ViewerEngine viewer(&sink, nullptr, [](const DecoderConfig& c, std::string*) {
        return std::make_unique<Decoder>(c, std::make_shared<State>());
    });
    check(viewer.Start("127.0.0.1", config.port, 0, host->server_fingerprint()) && announce.get() &&
          until([&] { return viewer.Snapshot().state == ViewerState::kStreaming; }),
          "view-only engine connects for switch reply test");
    uint16_t index = 0;
    uint64_t first_id = 0, latest_id = 0;
    auto fence = [&] {
        const auto before = viewer.Snapshot().display_mode_lists;
        DisplayModeList list; list.display = 0;
        check(host->send_display_modes(list).ok() && until([&] {
            return viewer.Snapshot().display_mode_lists > before;
        }), "ordered control barrier reaches the native snapshot");
    };
    check(host->send_display_switch_result(0, DisplaySwitchCode::Ok, {}, 0).ok() &&
          host->send_display_switch_result(0, DisplaySwitchCode::Failed, "unsolicited", 2).ok(),
          "follow and unknown replies arrive before any explicit choice");
    fence();
    check(viewer.Snapshot().display_switches == 0 && viewer.Snapshot().display_switch_failures == 0 &&
          viewer.Snapshot().display_switch_request_id == 0, "unsolicited replies cannot become explicit completions");
    check(viewer.SwitchDisplay(1, 101) && until([&] { return host->take_display_switch_request(index, &first_id); }) && index == 1 && first_id != 0,
          "host holds first switch without replying");
    check(viewer.SwitchDisplay(0, 102) && until([&] { return host->take_display_switch_request(index, &latest_id); }) && index == 0 && latest_id > first_id,
          "newer switch reaches host before old reply");
    check(host->send_display_switch_result(1, DisplaySwitchCode::Ok, {}, first_id).ok(), "release old switch reply");
    fence();
    const auto stale = viewer.Snapshot();
    check(stale.display_switches == 0 && stale.display_switch_failures == 0,
          "old reply cannot complete the newest native switch");
    check(host->send_display_switch_result(0, DisplaySwitchCode::Ok, {}, latest_id).ok(), "accept newest switch");
    fence();
    check(viewer.Snapshot().display_switches == 1 && viewer.Snapshot().display_switch_request_id == 102 &&
          viewer.Snapshot().display_switch_index == 0 && viewer.Snapshot().display_switch_code == 0,
          "accepted switch returns caller tag and target across QUIC");

    uint64_t middle_id = 0;
    auto send = [&](uint16_t target, uint64_t caller, uint64_t& wire) {
        check(viewer.SwitchDisplay(target, caller) && until([&] { return host->take_display_switch_request(index, &wire); }) && index == target,
              "each fast selection gets its own wire id");
    };
    send(1, 201, first_id); send(0, 202, middle_id); send(1, 203, latest_id);
    check(host->send_display_switch_result(1, DisplaySwitchCode::Ok, {}, first_id).ok() &&
          host->send_display_switch_result(0, DisplaySwitchCode::Failed, "old failure", middle_id).ok(),
          "return both stale answers after selecting the same output again");
    fence();
    check(viewer.Snapshot().display_switches == 1 && viewer.Snapshot().display_switch_failures == 0,
          "repeated target cannot make an old success or failure current");
    check(host->send_display_switch_result(1, DisplaySwitchCode::Busy, "latest refusal", latest_id).ok() &&
          host->send_display_switch_result(0, DisplaySwitchCode::Ok, {}, 0).ok() &&
          host->send_display_switch_result(1, DisplaySwitchCode::Ok, {}, first_id).ok(),
          "follow and obsolete events arrive immediately after the latest reply");
    fence();
    auto completed = viewer.Snapshot();
    check(completed.display_switch_failures == 1 && completed.display_switch_request_id == 203 &&
          completed.display_switch_index == 1 && completed.display_switch_code == static_cast<int>(DisplaySwitchCode::Busy) &&
          completed.display_switch_error == "latest refusal", "latest refusal survives transport coalescing");
    check(host->send_display_switch_result(1, DisplaySwitchCode::Ok, {}, latest_id).ok(), "send duplicate conflicting reply");
    fence();
    check(viewer.Snapshot().display_switches == 1 && viewer.Snapshot().display_switch_failures == 1,
          "duplicate request id cannot complete twice");
    send(0, 204, latest_id);
    check(host->send_display_switch_result(1, DisplaySwitchCode::Ok, {}, latest_id).ok() &&
          host->send_display_switch_result(0, DisplaySwitchCode::Ok, {}, latest_id + 100).ok(),
          "inject wrong target and unknown future id");
    fence();
    check(viewer.Snapshot().display_switch_request_id == 203, "unrelated replies cannot consume the result slot");
    check(host->send_display_switch_result(0, DisplaySwitchCode::Ok, {}, latest_id).ok(), "return matching answer after unrelated events");
    fence();
    check(viewer.Snapshot().display_switch_request_id == 204 && viewer.Snapshot().display_switches == 2 &&
          viewer.Snapshot().display_switch_error.empty(), "correct answer still completes after mismatches");
    send(1, 205, latest_id);
    viewer.Stop();
    check(!viewer.SwitchDisplay(1, 206), "stopped viewer rejects a new display choice");
    host.reset();
    config.port = port();
    host = QuicSession::create_server(config, &error);
    check(host != nullptr, "create fresh endpoint after stopping with a pending switch");
    announce = announce_host();
    check(viewer.Start("127.0.0.1", config.port, 0, host->server_fingerprint()) && announce.get() &&
          until([&] { return viewer.Snapshot().state == ViewerState::kStreaming; }),
          "same engine reconnects with a fresh display request scope");
    const auto fresh = viewer.Snapshot();
    check(fresh.display_switches == 0 && fresh.display_switch_failures == 0 &&
          fresh.display_switch_request_id == 0 && fresh.display_switch_error.empty(),
          "reconnect clears old result and pending request state");
    send(1, 101, first_id);
    check(host->send_display_switch_result(1, DisplaySwitchCode::Ok, {}, first_id).ok(),
          "accept a reused caller tag on the new connection");
    fence();
    check(viewer.Snapshot().display_switches == 1 && viewer.Snapshot().display_switch_request_id == 101 &&
          viewer.Snapshot().display_switch_index == 1, "new connection completes its own switch exactly once");
    viewer.Stop();
}
void display_control_replies(const std::string& kind) {
    QuicServerConfig config;
    config.bind_address = "127.0.0.1"; config.port = port();
    config.allow_input = true;
    config.dry_run_input = true;
    config.authenticate = [](const ClientRequest&) {
        ClientAuthResult result; result.action = ClientAuthAction::Allow;
        result.permissions = kPermissionInput; return result;
    };
    std::string error;
    auto host = QuicSession::create_server(config, &error);
    check(host != nullptr, "create display-control QUIC endpoint");
    auto info = description(0, 0, 640).info;
    info.input_enabled = true;
    info.display_topology_revision = 7;
    info.displays = {{"left", 0, 0, 640, 480, 0, true}, {"right", 640, 0, 1280, 480, 0, false}};
    auto announce = std::async(std::launch::async, [&] {
        return host->wait_for_client(5s).ok() && host->announce(info).ok();
    });
    Sink sink;
    auto decoder_state = std::make_shared<State>();
    ViewerEngine viewer(&sink, nullptr, [decoder_state](const DecoderConfig& c, std::string*) {
        return std::make_unique<Decoder>(c, decoder_state);
    });
    struct Release { std::shared_ptr<State> state; ~Release() { state->release(); } } release{decoder_state};
    check(viewer.Start("127.0.0.1", config.port, 0, host->server_fingerprint()) && announce.get() &&
          until([&] { return viewer.Snapshot().state == ViewerState::kStreaming; }), "connect control-reply engine");
    unsigned barrier = 0;
    auto fence = [&] {
        info.origin_y = ++barrier;
        check(host->refresh_stream(info).ok() && until([&] {
            return viewer.Snapshot().origin_y == static_cast<int>(barrier);
        }), "ordered control marker reaches the engine");
        // StreamInfo publishes its origin before the loop drains every control
        // result. A frame sent only after that marker forces another receive/
        // result-drain pass; the received counter is published after that pass.
        const auto before_frame = viewer.Snapshot().received;
        FrameHeader header; header.width = 640; header.height = 480;
        header.keyframe = header.idr = true;
        const uint8_t bytes[]{0x80, 0x02};
        check(host->send_frame_nowait(header, bytes, sizeof(bytes)).ok() && until([&] {
            return viewer.Snapshot().received > before_frame;
        }), "frame publication proves preceding control replies were drained");
    };
    uint16_t display = 0, width = 0, height = 0, hz = 0;
    uint8_t flags = 0;
    uint64_t first = 0, middle = 0, latest = 0;
    if (kind == "recovery") {
        const std::string preserved = "external display changes were preserved; the original layout was not reapplied";
        check(host->send_privacy_mode_state(false, PrivacyModeCode::Ok, preserved).ok() && until([&] {
            return viewer.Snapshot().privacy_updates == 1;
        }), "successful privacy release reaches native viewer");
        check(viewer.Snapshot().privacy_error == preserved && !viewer.Snapshot().privacy_enabled,
              "successful privacy release retains external-layout explanation");
        DisplayControlState control;
        control.code = DisplayControlCode::Ok; control.reason = preserved;
        check(host->send_display_control_state(control).ok() && until([&] {
            return viewer.Snapshot().display_control_updates > 0 && viewer.Snapshot().display_control.reason == preserved;
        }), "successful management release retains external-layout explanation");
        check(host->send_privacy_mode_state(false, PrivacyModeCode::Failed, "restore pending").ok() && until([&] {
            return viewer.Snapshot().privacy_updates == 2;
        }) && viewer.Snapshot().privacy_error == "restore pending", "failed privacy restore retains its error");
        check(host->send_privacy_mode_state(false, PrivacyModeCode::Ok, {}).ok() && until([&] {
            return viewer.Snapshot().privacy_updates == 3;
        }) && viewer.Snapshot().privacy_error.empty(), "ordinary success clears an older explanation");
        check(host->send_privacy_mode_state(false, PrivacyModeCode::Ok, preserved).ok() && until([&] {
            return viewer.Snapshot().privacy_updates == 4;
        }), "retain a final release explanation before reconnect");
        DisplayRecoveryState state;
        state.pending = 2; state.reason = "driver rejected restoration";
        state.topology_pending = 1; state.topology_reason = "topology guardian is retrying";
        state.modes_busy = true; state.occupancy_known = true;
        check(!viewer.Snapshot().display_recovery_received, "new engine has no claimed host recovery state");
        check(host->send_display_recovery_state(state).ok() && until([&] {
            return viewer.Snapshot().display_recovery_received && viewer.Snapshot().display_recovery == state;
        }), "pending host recovery reaches the native viewer without a mode request");
        state.pending = 0; state.reason.clear(); state.restored = 1; state.skipped = 1;
        state.topology_pending = 0; state.topology_reason.clear(); state.topology_restored = 2; state.topology_skipped = 3;
        check(host->send_display_recovery_state(state).ok() && until([&] { return viewer.Snapshot().display_recovery == state; }),
              "orphan occupancy remains visible after local pending queue clears");
        state.modes_busy = false; state.occupancy_known = false;
        check(host->send_display_recovery_state(state).ok() && until([&] { return viewer.Snapshot().display_recovery == state; }),
              "unknown ownership is not replaced with an available state");
        state.occupancy_known = true;
        check(host->send_display_recovery_state(state).ok() && until([&] { return viewer.Snapshot().display_recovery == state; }),
              "restored and externally skipped outcomes remain distinct");
    } else if (kind == "topology") {
        uint64_t topology = 0;
        check(viewer.RequestDisplayModes(0, 101, 7) && until([&] {
            return host->take_list_display_modes_request(display, &first, &topology);
        }) && topology == 7, "mode query carries the UI topology revision");
        DisplayModeList list; list.display = 0; list.request_id = first;
        list.modes = {{640, 480, 60, true}};
        check(host->send_display_modes(list).ok(), "populate initial mode cache"); fence();
        check(viewer.Snapshot().display_modes.size() == 1 &&
              viewer.Snapshot().display_modes_topology_revision == 7, "mode cache remembers its output generation");
        const auto entered = decoder_state->entered.load();
        { std::lock_guard lock(decoder_state->mutex); decoder_state->hold = true; }
        FrameHeader held; held.width = 640; held.height = 480; held.keyframe = held.idr = true;
        const uint8_t bytes[]{0x80, 0x02};
        check(host->send_frame_nowait(held, bytes, sizeof(bytes)).ok() &&
              until([&] { return decoder_state->entered > entered; }), "hold worker before queuing indexed controls");
        check(viewer.RequestDisplayModes(0, 102, 7) && viewer.SetDisplayMode(0, 800, 600, 60, 201, 7) &&
              viewer.SwitchDisplay(1, 301, 7) && viewer.CaptureDisplays({401, {}, {}, {1}}, 7),
              "queue every indexed control against original output map");
        info.display_topology_revision = 8;
        std::swap(info.displays[0], info.displays[1]);
        const auto probes = host->latency().replies;
        check(host->refresh_stream(info).ok() && host->send_latency_probe().ok() &&
              until([&] { return host->latency().replies > probes; }), "transport receives reordered topology before worker resumes");
        decoder_state->release();
        check(until([&] { return host->take_list_display_modes_request(display, &latest, &topology); }) &&
              topology == 7, "queued list does not silently adopt transport's newer topology");
        check(until([&] { return host->take_set_display_mode_request(display, width, height, hz, &first, &topology); }) &&
              topology == 7, "queued mode retains original topology");
        check(until([&] { return host->take_display_switch_request(display, &middle, &topology); }) &&
              topology == 7, "queued switch retains original topology");
        CaptureDisplaysRequest capture;
        check(until([&] { return host->take_capture_displays_request(capture); }) &&
              capture.topology_revision == 7, "queued subscription retains original topology");
        fence();
        check(viewer.Snapshot().display_topology_revision == 8 && viewer.Snapshot().display_modes.empty(),
              "topology publication invalidates cached modes");
        list.request_id = latest;
        check(host->send_display_modes(list).ok(), "release old-generation mode result"); fence();
        check(viewer.Snapshot().display_modes.empty(), "late old-generation query cannot refill the cache");
        check(!viewer.RequestDisplayModes(0, 103, 7) && !viewer.SetDisplayMode(0, 800, 600, 60, 202, 7) &&
              !viewer.SwitchDisplay(1, 302, 7) && !viewer.CaptureDisplays({402, {}, {}, {1}}, 7),
              "stale UI generation is rejected at native admission");
        check(viewer.RequestDisplayModes(0, 104, 8) && until([&] {
            return host->take_list_display_modes_request(display, &latest, &topology);
        }) && topology == 8, "fresh query uses the new generation");
        list.request_id = latest;
        check(host->send_display_modes(list).ok(), "complete fresh query"); fence();
        check(viewer.Snapshot().display_modes_topology_revision == 8 &&
              viewer.Snapshot().display_modes.size() == 1, "new generation can populate usable modes");
    } else if (kind == "list") {
        auto query = [&](uint16_t target, uint64_t caller, uint64_t& id) {
            check(viewer.RequestDisplayModes(target, caller) && until([&] {
                return host->take_list_display_modes_request(display, &id);
            }) && display == target && id != 0, "tracked list query reaches host");
        };
        query(0, 101, first); query(1, 102, middle); query(0, 103, latest);
        DisplayModeList list; list.display = 0; list.modes = {{640, 480, 60, true}};
        list.request_id = first;
        check(host->send_display_modes(list).ok(), "release old same-output mode list");
        fence();
        check(viewer.Snapshot().display_mode_lists == 0, "old list cannot replace the latest output query");
        list.request_id = latest; list.display = 1;
        check(host->send_display_modes(list).ok(), "send list for wrong target");
        list.display = 0; list.request_id = latest + 10;
        check(host->send_display_modes(list).ok(), "send list for unknown request");
        fence();
        check(viewer.Snapshot().display_mode_lists == 0, "mismatched list does not consume the current query");
        list.request_id = latest;
        check(host->send_display_modes(list).ok(), "send matching mode list"); fence();
        auto status = viewer.Snapshot();
        check(status.display_modes_request_id == 103 && status.display_mode_lists == 1 &&
              status.display_modes.size() == 1 && status.display_modes[0].width == 640,
              "current list returns caller id and usable modes");
        list.code = DisplayModeCode::Failed; list.reason = "duplicate refusal";
        check(host->send_display_modes(list).ok(), "send duplicate list refusal"); fence();
        check(viewer.Snapshot().display_mode_lists == 1, "same query cannot complete twice");
        query(1, 104, latest); list.display = 1; list.request_id = latest;
        check(host->send_display_modes(list).ok(), "refuse current list"); fence();
        status = viewer.Snapshot();
        check(status.display_modes_request_id == 104 && status.display_mode_lists == 2 &&
              status.display_modes.empty() && status.display_modes_code != 0, "current refusal clears stale selectable modes");
    } else if (kind == "mode") {
        auto change = [&](uint16_t w, uint64_t caller, uint64_t& id) {
            check(viewer.SetDisplayMode(0, w, 600, 60, caller) && until([&] {
                return host->take_set_display_mode_request(display, width, height, hz, &id);
            }) && width == w && id != 0, "tracked mode change reaches host");
        };
        change(800, 201, first); change(1024, 202, middle); change(800, 203, latest);
        check(host->send_display_mode_result(0, 800, 600, 60, DisplayModeCode::Failed, "old refusal", first).ok(), "release old mode result");
        fence();
        check(viewer.Snapshot().display_mode_failures == 0, "old mode refusal cannot complete the newest request");
        check(host->send_display_mode_result(0, 1024, 600, 60, DisplayModeCode::Ok, {}, latest).ok() &&
              host->send_display_mode_result(0, 800, 600, 60, DisplayModeCode::Ok, {}, latest + 10).ok(), "send mismatched mode replies");
        fence();
        check(viewer.Snapshot().display_mode_changes == 0, "mismatches cannot consume the mode result");
        check(host->send_display_mode_result(0, 800, 600, 60, DisplayModeCode::Ok, {}, latest).ok(), "complete matching mode change"); fence();
        auto status = viewer.Snapshot();
        check(status.display_mode_changes == 1 && status.display_mode_request_id == 203 &&
              status.display_mode_index == 0 && status.display_mode_code == 0, "successful mode returns caller tag");
        check(host->send_display_mode_result(0, 800, 600, 60, DisplayModeCode::Failed, "duplicate", latest).ok(), "send conflicting duplicate mode reply"); fence();
        check(viewer.Snapshot().display_mode_failures == 0, "duplicate mode failure cannot replace success");
        change(1024, 204, latest);
        check(host->send_display_mode_result(0, 1024, 600, 60, DisplayModeCode::Busy, "current refusal", latest).ok(), "refuse current mode"); fence();
        status = viewer.Snapshot();
        check(status.display_mode_failures == 1 && status.display_mode_request_id == 204 &&
              status.display_mode_error == "current refusal", "latest mode refusal retains its identity");
    } else {
        auto follow = [&](bool enabled, uint64_t caller, uint64_t& id) {
            check(viewer.SetDisplayFollow(enabled, false, caller) && until([&] {
                return host->take_display_follow_request(flags, &id);
            }) && flags == (enabled ? kDisplayFollowCursor : 0) && id != 0, "tracked follow request reaches host");
        };
        follow(true, 301, first); follow(false, 302, latest);
        check(host->send_display_follow_state({kDisplayFollowCursor, DisplayFollowCode::Ok, {}, first}).ok(), "release old follow state"); fence();
        check(viewer.Snapshot().display_follow_flags == 0 && viewer.Snapshot().display_follow_results == 0,
              "old follow enable cannot override the newest disable");
        check(host->send_display_follow_state({0, DisplayFollowCode::Ok, {}, latest}).ok(), "complete follow disable"); fence();
        check(viewer.Snapshot().display_follow_request_id == 302 && viewer.Snapshot().display_follow_results == 1,
              "current disable returns caller tag");
        follow(true, 303, latest);
        check(host->send_display_follow_state({kDisplayFollowCursor, DisplayFollowCode::Ok, {}, latest}).ok() &&
              host->send_display_follow_state({0, DisplayFollowCode::Failed, "permission revoked", 0}).ok(),
              "send command completion immediately followed by host revocation"); fence();
        auto status = viewer.Snapshot();
        check(status.display_follow_request_id == 303 && status.display_follow_notifications == 1 &&
              status.display_follow_results == 3 && status.display_follow_flags == 0 &&
              status.display_follow_error == "permission revoked", "revocation and command completion both survive coalescing in order");
        check(status.display_follow_request_flags == kDisplayFollowCursor &&
              status.display_follow_request_code == 0 && status.display_follow_request_error.empty(),
              "host revocation cannot rewrite the command completion flags or code");
        check(host->send_display_follow_state({kDisplayFollowCursor, DisplayFollowCode::Ok, {}, latest}).ok() &&
              host->send_display_follow_state({kDisplayFollowCursor, DisplayFollowCode::Ok, {}, latest + 10}).ok(), "send duplicate and unknown follow enables"); fence();
        check(viewer.Snapshot().display_follow_flags == 0 && viewer.Snapshot().display_follow_results == 3,
              "duplicate or unknown enable cannot undo revocation");
        follow(true, 304, latest);
        check(host->send_display_follow_state({0, DisplayFollowCode::Unsupported, "current refusal", latest}).ok(), "refuse newest follow request"); fence();
        check(viewer.Snapshot().display_follow_request_id == 304 && viewer.Snapshot().display_follow_results == 4,
              "current follow refusal returns its caller id");
        check(host->send_display_follow_state({0, DisplayFollowCode::Ok, {}, 0}).ok(),
              "successful host notification follows a failed command"); fence();
        status = viewer.Snapshot();
        check(status.display_follow_request_id == 304 && status.display_follow_code == 0 &&
              status.display_follow_request_code == static_cast<int>(DisplayFollowCode::Unsupported) &&
              status.display_follow_request_error == "current refusal" && status.display_follow_request_flags == 0,
              "notification cannot turn a refused command into an applied barrier");
        follow(true, 305, latest);
        check(host->send_display_follow_state({kDisplayFollowCursor, DisplayFollowCode::Ok, {}, latest}).ok(), "enable follow before local send failure");
        fence();
        const auto entered = decoder_state->entered.load();
        { std::lock_guard lock(decoder_state->mutex); decoder_state->hold = true; }
        FrameHeader held; held.width = 640; held.height = 480; held.keyframe = held.idr = true;
        const uint8_t bytes[]{0x80, 0x02};
        check(host->send_frame_nowait(held, bytes, sizeof(bytes)).ok() && until([&] {
            return decoder_state->entered > entered;
        }), "hold worker so queued follow is not sent yet");
        check(viewer.SetDisplayFollow(false, false, 306) && host->set_permissions(0).ok(),
              "revoke input after queueing but before transport send");
        const auto probes = host->latency().replies;
        check(host->send_latency_probe().ok() && until([&] { return host->latency().replies > probes; }),
              "transport processed the ordered revocation while decoder remains held");
        decoder_state->release();
        check(until([&] { return viewer.Snapshot().display_follow_request_id == 306; }), "local send failure completes its caller tag");
        status = viewer.Snapshot();
        check(status.display_follow_code != 0 && status.display_follow_flags == kDisplayFollowCursor,
              "local send failure preserves last known host flags");
        check(host->send_display_follow_state({0, DisplayFollowCode::Failed, "permission revoked", 0}).ok(), "host confirms following is disabled");
        fence();
        check(viewer.Snapshot().display_follow_flags == 0, "only actual host notification changes effective follow state");
    }
    check(host->set_permissions(0).ok() && until([&] { return !viewer.Snapshot().input_enabled; }),
          "revocation reaches native control admission");
    check(!viewer.SetDisplayMode(0, 800, 600, 60, 901) && !viewer.SetDisplayFollow(true, false, 902),
          "revoked input rejects mode changes and following");
    check(viewer.RequestDisplayModes(0, 903), "view-only mode queries remain allowed");
    viewer.Stop();
    check(!viewer.RequestDisplayModes(0) && !viewer.SetDisplayMode(0, 800, 600, 60) &&
          !viewer.SetDisplayFollow(true, false), "stopped engine rejects display control requests");
    if (kind == "follow" || kind == "recovery") {
        host.reset(); config.port = port();
        host = QuicSession::create_server(config, &error);
        check(host != nullptr, "create new control endpoint for the same engine");
        announce = std::async(std::launch::async, [&] {
            return host->wait_for_client(5s).ok() && host->announce(info).ok();
        });
        check(viewer.Start("127.0.0.1", config.port, 0, host->server_fingerprint()) && announce.get() &&
              until([&] { return viewer.Snapshot().state == ViewerState::kStreaming; }), "reconnect the same control engine");
        const auto fresh = viewer.Snapshot();
        check(!fresh.display_recovery_received && fresh.display_recovery == DisplayRecoveryState{},
              "reconnect never carries old host recovery state into the new connection");
        check(fresh.privacy_updates == 0 && fresh.privacy_error.empty() && fresh.display_control.reason.empty(),
              "reconnect clears prior privacy and management release explanations");
        check(fresh.display_mode_lists == 0 && fresh.display_mode_changes == 0 && fresh.display_mode_failures == 0 &&
              fresh.display_modes_request_id == 0 && fresh.display_mode_request_id == 0 &&
              fresh.display_follow_request_id == 0 && fresh.display_follow_notifications == 0 && fresh.display_follow_results == 0 &&
              fresh.display_follow_request_flags == 0 && fresh.display_follow_request_code == 0 && fresh.display_follow_request_error.empty(),
              "reconnect clears control results, caller ids and notification counters");
        check(viewer.RequestDisplayModes(0, 101) && until([&] { return host->take_list_display_modes_request(display, &first); }) &&
              viewer.SetDisplayMode(0, 800, 600, 60, 201) && until([&] { return host->take_set_display_mode_request(display, width, height, hz, &middle); }) &&
              viewer.SetDisplayFollow(true, false, 301) && until([&] { return host->take_display_follow_request(flags, &latest); }),
              "new connection accepts reused caller tags for every control family");
        DisplayModeList list; list.display = 0; list.request_id = first; list.modes = {{640, 480, 60, true}};
        check(host->send_display_modes(list).ok() &&
              host->send_display_mode_result(0, 800, 600, 60, DisplayModeCode::Ok, {}, middle).ok() &&
              host->send_display_follow_state({kDisplayFollowCursor, DisplayFollowCode::Ok, {}, latest}).ok(), "complete new-connection controls");
        fence();
        const auto done = viewer.Snapshot();
        check(done.display_modes_request_id == 101 && done.display_mode_lists == 1 &&
              done.display_mode_request_id == 201 && done.display_mode_changes == 1 &&
              done.display_follow_request_id == 301 && done.display_follow_results == 1 &&
              done.display_follow_flags == kDisplayFollowCursor, "new-connection results cannot be deduplicated by old state");
        viewer.Stop();
    }
}
}
int main(int argc, char** argv) {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) return 1;
    int result = 0;
    try { if (argc > 1 && std::string(argv[1]) == "--switch-replies") display_switch_replies();
        else if (argc > 2 && std::string(argv[1]) == "--control-replies") display_control_replies(argv[2]);
        else if (argc > 1) engine_transport(); else { independent_workers(); screenshot_rebind(); } }
    catch (const std::exception& e) { std::printf("FAIL %s\n", e.what()); result = 1; }
    WSACleanup(); return result;
}
