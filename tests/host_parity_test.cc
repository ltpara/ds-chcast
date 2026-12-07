#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <future>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "chast/security.h"
#include "chast/decoder.h"
#include "clipboard_stub.h"
#include "host_media_stub.h"
#include "../src/host/display_mode_recovery.h"
#include "../src/host/display_topology_recovery.h"
#include "service_control.h"
#include "elevation_handoff.h"
#include "portable_helper_protocol.h"
#include "portable_helper_authorization.h"
#include "portable_helper_manager_channel.h"
#include "portable_helper_manager_task.h"
#include "portable_helper_input_journal.h"
#include "portable_helper_input_journal_store.h"
#include "portable_helper_input_cleanup.h"
#include "portable_helper_supervisor.h"
#include "portable_helper_win32_supervisor.h"
#include "portable_helper_service_channel.h"
#include "portable_helper_approved_session.h"
#include "portable_helper_service_worker.h"
#include "portable_helper_worker_session.h"
#include "platform.h"
#include "chast/user_context.h"
#include "chast/png.h"
#include "chast/machine_state_security.h"

namespace {
using namespace chast;
using namespace std::chrono_literals;
int failures = 0;

void require(bool condition, const char* message) {
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", message);
    if (!condition) throw std::runtime_error(message);
}

bool begin_local_approval_test_grant(
    chast::host::PortableHelperAuthorization& authorization,
    const chast::host::PortableHelperInstanceId& instance_id,
    const chast::host::PortableHelperConnectionId& connection_id,
    uint32_t windows_session_id, uint32_t operations,
    chast::host::PortableHelperGrant* grant, std::string* error) {
    chast::host::PortableHelperLocalApprovalGate gate;
    chast::host::PortableHelperPendingApproval pending;
    chast::host::PortableHelperLocalApprovalReceipt receipt;
    if (!gate.QueueRemoteRequest(instance_id, connection_id, windows_session_id,
                                 operations, &pending, error)) {
        return false;
    }
    const bool approved = gate.Approve(
        std::move(pending), operations,
        [](const chast::host::PortableHelperApprovalRequestView& request,
           uint32_t approved_operations, std::string* revalidation_error) {
            if (request.windows_session_id == 0 ||
                request.requested_operations != approved_operations) {
                if (revalidation_error != nullptr)
                    *revalidation_error = "test local consent context changed";
                return false;
            }
            return true;
        },
        &receipt, error);
    return approved &&
        authorization.BeginGrant(std::move(receipt), grant, error);
}

template<class Predicate> bool until(Predicate predicate, std::chrono::milliseconds timeout = 3s) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    do {
        if (predicate()) return true;
        std::this_thread::sleep_for(10ms);
    } while (std::chrono::steady_clock::now() < end);
    return predicate();
}
uint16_t free_port() {
    const SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int bound = bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    int size = sizeof(addr);
    const int read = getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &size);
    closesocket(sock);
    require(bound == 0 && read == 0, "allocate loopback port");
    return ntohs(addr.sin_port);
}

struct Fixture {
    HostServerConfig config;
    std::shared_ptr<host_test::MediaState> media;
    std::unique_ptr<HostServer> host;
    std::filesystem::path root;
    uint16_t port = free_port();
    Fixture() {
        root = std::filesystem::temp_directory_path() /
            ("chast-parity-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(port));
        std::filesystem::create_directories(root);
        config.settings.bind_address = "127.0.0.1";
        config.settings.port = port;
        config.settings.carrier = config.settings.tunnel = false;
        config.settings.max_viewers = 8;
        config.settings.auth_mode = HostAuthMode::Password;
        config.settings.password_hash = hash_password("parity-test-password");
        config.settings.file_receive_directory = root.string();
        config.settings.audit_spool = (root / "audit.jsonl").string();
        config.settings.allow_input = config.settings.allow_audio = true;
        config.settings.allow_file_transfer = config.settings.allow_clipboard = true;
        config.settings.allow_remote_config = config.settings.allow_terminal = true;
        config.settings.allow_session_select = config.settings.allow_os_login = true;
        config.service_mode = true;
        config.power_request_factory = [](bool, std::string*) {
            return std::make_unique<ISessionPowerRequest>();
        };
        config.first_client_timeout_ms = 0;
        config.log = [](const std::string& s) { std::printf("  host: %s\n", s.c_str()); };
        config.list_sessions = [](std::vector<RemoteSession>& sessions, std::string*) {
            sessions = {{1, "test-user", true, true}, {2, "other-user", true, false}};
            return true;
        };
        config.select_session = [](uint32_t, std::string* error) {
            *error = "test backend refusal";
            return false;
        };
        config.os_login_state = [] { return OsLoginStatus{OsLoginState::Locked, {}}; };
        config.os_login = [](const std::string&, std::string*) { return true; };
        config.host_control = [](HostAction, bool, std::string*) { return true; };
        config.send_sas = [](std::string*) { return true; };
        use_empty_clipboard(config);
        media = host_test::use_media(config);
    }
    ~Fixture() {
        if (host) host->stop();
        host.reset();
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    void start() {
        std::string error;
        host = HostServer::create(config, &error);
        if (!host) throw std::runtime_error("host create: " + error);
        host->start();
        require(until([&] { return host->status().state == HostState::Listening; }), "host listening");
    }
    std::unique_ptr<QuicSession> connect(SessionMode mode = SessionMode::Desktop,
            PermissionMask mask = kPermissionAll, std::string ref = {},
            uint16_t display = kDisplayAuto, ServerInfo* description = nullptr,
            VideoCodecMask decoders = kVideoCodecAll,
            std::optional<StreamCodecPreference> preference = {},
            VideoCodecMask decoders_444 = 0,
            VideoChroma prefer_chroma = VideoChroma::Yuv420) {
        QuicClientConfig cfg;
        cfg.host = "127.0.0.1";
        cfg.port = port;
        cfg.password = "parity-test-password";
        cfg.pinned_fingerprint = host->status().fingerprint;
        cfg.requested_permissions = mask;
        cfg.session_mode = mode;
        cfg.decoding_codecs = decoders;
        cfg.decoding_444 = decoders_444;
        cfg.prefer_chroma = prefer_chroma;
        cfg.codec_preference = preference.value_or(config.settings.codec == VideoCodec::Hevc ?
            StreamCodecPreference::Hevc : config.settings.codec == VideoCodec::Av1 ?
            StreamCodecPreference::Av1 : StreamCodecPreference::H264);
        cfg.audit_ref = std::move(ref);
        std::string error;
        auto viewer = QuicSession::create_client(cfg, &error);
        if (!viewer) throw std::runtime_error("client create: " + error);
        Error result = viewer->connect(6s);
        if (!result.ok()) throw std::runtime_error(result.to_string());
        ServerInfo info;
        result = viewer->handshake(info, 8s, display);
        if (!result.ok()) throw std::runtime_error("handshake: " + result.to_string());
        if (description) *description = info;
        return viewer;
    }
};

struct FakeElevation : IElevationTask {
    std::atomic<ElevationCode> code{ElevationCode::Pending};
    std::atomic<bool> committed{false}, cancelled{false};
    ElevationState poll() override { return {0, code.load(), {}}; }
    void commit() override { committed = true; }
    void cancel() override { if (!committed) cancelled = true; }
};

struct FakeHelperCaptureTask final : IElevationTask {
    std::atomic<ElevationCode> code{ElevationCode::Pending};
    std::atomic<bool> cancelled{false};
    std::atomic<uint64_t> frames{0};
    std::atomic<unsigned> capture_started{0};
    std::atomic<unsigned> capture_finished{0};
    std::atomic<unsigned> delay_ms{0};
    std::atomic<bool> fail_next_capture{false};

    ElevationState poll() override {
        const ElevationCode current = code.load();
        return {0, current, current == ElevationCode::Failed
            ? "simulated helper Capture RPC failure" : std::string{}};
    }
    void commit() override {}
    void cancel() override {
        cancelled = true;
        code = ElevationCode::Cancelled;
    }
    bool capture_ready() const override {
        return code.load() == ElevationCode::HelperReady && !cancelled.load();
    }
    bool capture_frame(ElevationCaptureFrame* frame, std::string* error) override {
        if (error) error->clear();
        if (!frame || !capture_ready()) {
            if (error) *error = "fake helper is not ready";
            return false;
        }
        ++capture_started;
        const unsigned delay = delay_ms.load();
        if (delay) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        ++capture_finished;
        if (fail_next_capture.exchange(false)) {
            code = ElevationCode::Failed;
            if (error) *error = "simulated helper Capture RPC failure";
            return false;
        }
        constexpr uint32_t width = 640, height = 480;
        frame->width = width;
        frame->height = height;
        frame->frame_number = ++frames;
        frame->bgra.assign(static_cast<size_t>(width) * height * 4u, 0x7f);
        return true;
    }
};

class ManagerBackedCaptureTask final : public IElevationTask {
public:
    explicit ManagerBackedCaptureTask(
        std::shared_ptr<chast::host::PortableHelperElevatedManagerTask> manager)
        : manager_(std::move(manager)) {}

    ElevationState poll() override { return manager_->poll(); }
    void commit() override { manager_->commit(); }
    void cancel() override { manager_->cancel(); }
    ElevationCleanupStatus cleanup_status() const override { return manager_->cleanup_status(); }
    bool capture_ready() const override { return manager_->ready(); }

    bool capture_frame(ElevationCaptureFrame* frame,
                       std::string* error) override {
        if (error != nullptr) error->clear();
        if (frame == nullptr) {
            if (error != nullptr) *error = "missing manager-backed frame output";
            return false;
        }
        chast::host::PortableHelperCapturedFrame captured;
        if (!manager_->CaptureFrame(&captured, error)) return false;
        uint32_t width = 0;
        uint32_t height = 0;
        std::vector<uint8_t> bgra;
        if (!chast::decode_png_bgra(captured.png.data(), captured.png.size(),
                                    width, height, bgra, error) ||
            width != captured.width || height != captured.height ||
            captured.frame_number == 0 ||
            bgra.size() != static_cast<uint64_t>(width) * height * 4u) {
            if (error != nullptr && error->empty())
                *error = "manager-backed capture returned invalid frame metadata";
            return false;
        }
        frame->width = width;
        frame->height = height;
        frame->frame_number = captured.frame_number;
        frame->bgra = std::move(bgra);
        return true;
    }

private:
    std::shared_ptr<chast::host::PortableHelperElevatedManagerTask> manager_;
};

ElevationState elevation_answer(QuicSession& viewer, uint32_t id, ElevationCode code) {
    ElevationState result;
    require(until([&] {
        ElevationState item;
        while (viewer.take_elevation_state(item)) {
            if (item.request_id == id && item.code == code) { result = item; return true; }
        }
        return false;
    }), "receive correlated elevation state");
    return result;
}

void elevation_permissions() {
    Fixture f;
    auto task = std::make_shared<FakeElevation>();
    std::atomic<unsigned> launches{0};
    std::mutex context_mutex;
    ElevationRequestContext last_context;
    f.config.elevation_state = [] { return ElevationState{0, ElevationCode::Available, {}}; };
    f.config.request_elevation = [&](const ElevationRequestContext& context) {
        {
            std::lock_guard lock(context_mutex);
            last_context = context;
        }
        ++launches;
        return task;
    };
    f.start();
    auto viewer = f.connect();
    elevation_answer(*viewer, 0, ElevationCode::Available);
    auto follower = f.connect();
    const auto sent = follower->request_elevation(8);
    if (sent.ok()) elevation_answer(*follower, 8, ElevationCode::Denied);
    require(launches == 0, "view-only follower cannot launch UAC");
    auto files = f.connect(SessionMode::FileTransfer);
    elevation_answer(*files, 0, ElevationCode::Unsupported);
    require(viewer->request_elevation(1).ok(), "controller requests local UAC");
    elevation_answer(*viewer, 1, ElevationCode::Pending);
    {
        std::lock_guard lock(context_mutex);
        const auto viewers = f.host->viewers();
        const auto owner = std::find_if(viewers.begin(), viewers.end(),
            [](const HostViewer& candidate) { return candidate.controls_input; });
        require(last_context.connection_id != 0 && last_context.request_id == 1 &&
                    last_context.mode == SessionMode::Desktop &&
                    (last_context.permissions & kPermissionInput) != 0 &&
                    owner != viewers.end() &&
                    last_context.connection_id == owner->id &&
                    last_context.peer_address == owner->peer_address,
                "elevation callback receives the exact live input-owning connection context");
    }
    require(viewer->request_elevation(2).ok(), "duplicate request reaches host");
    elevation_answer(*viewer, 2, ElevationCode::Busy);
    require(launches == 1 && !task->committed, "one pending launch; no premature takeover");
    for (const auto& connection : f.host->viewers()) {
        if (connection.controls_input) f.host->set_permissions(connection.id, kPermissionAll & ~kPermissionInput);
    }
    elevation_answer(*viewer, 1, ElevationCode::Denied);
    require(task->cancelled && !task->committed, "input revocation cancels pending elevation");
    files.reset(); follower.reset(); viewer.reset();
    f.host->stop(); f.host.reset();

    task = std::make_shared<FakeElevation>(); f.start(); viewer = f.connect();
    require(viewer->request_elevation(3).ok(), "request before disconnect");
    elevation_answer(*viewer, 3, ElevationCode::Pending);
    viewer.reset();
    require(until([&] { return task->cancelled.load(); }), "disconnect cancels uncommitted UAC");

    task = std::make_shared<FakeElevation>(); viewer = f.connect();
    require(viewer->request_elevation(4).ok(), "new controller can retry");
    elevation_answer(*viewer, 4, ElevationCode::Pending);
    task->code = ElevationCode::Restarting;
    elevation_answer(*viewer, 4, ElevationCode::Restarting);
    require(until([&] { return task->committed.load(); }), "host commits after queuing restarting response");
    viewer.reset(); f.host->stop();
    require(!task->cancelled, "ordinary teardown does not cancel committed handoff");
}

void helper_ready_state_tracks_the_viewer_lifetime() {
    Fixture fixture;
    auto task = std::make_shared<FakeElevation>();
    fixture.config.elevation_state = [] {
        return ElevationState{0, ElevationCode::Available, {}};
    };
    fixture.config.request_elevation =
        [task](const ElevationRequestContext&) { return task; };
    fixture.start();
    auto viewer = fixture.connect();
    elevation_answer(*viewer, 0, ElevationCode::Available);

    require(viewer->request_elevation(31).ok(),
            "viewer requests a per-connection elevated helper");
    elevation_answer(*viewer, 31, ElevationCode::Pending);
    task->code = ElevationCode::HelperReady;
    elevation_answer(*viewer, 31, ElevationCode::HelperReady);
    require(!task->cancelled.load(),
            "helper-ready status keeps its connection task alive");

    require(viewer->request_elevation(32).ok(),
            "viewer can still send a duplicate while a helper is active");
    elevation_answer(*viewer, 32, ElevationCode::Busy);
    require(!task->cancelled.load(),
            "a duplicate request does not revoke the active helper");

    viewer.reset();
    require(until([&] { return task->cancelled.load(); }),
            "viewer disconnect cancels its helper lifecycle task");

    Fixture shutdown_fixture;
    auto shutdown_task = std::make_shared<FakeElevation>();
    shutdown_fixture.config.elevation_state = [] {
        return ElevationState{0, ElevationCode::Available, {}};
    };
    shutdown_fixture.config.request_elevation =
        [shutdown_task](const ElevationRequestContext&) { return shutdown_task; };
    shutdown_fixture.start();
    auto shutdown_viewer = shutdown_fixture.connect();
    elevation_answer(*shutdown_viewer, 0, ElevationCode::Available);
    require(shutdown_viewer->request_elevation(33).ok(),
            "active helper viewer requests approval before host shutdown");
    elevation_answer(*shutdown_viewer, 33, ElevationCode::Pending);
    shutdown_task->code = ElevationCode::HelperReady;
    elevation_answer(*shutdown_viewer, 33, ElevationCode::HelperReady);
    require(!shutdown_task->cancelled.load(),
            "host shutdown scenario holds an active helper task");

    shutdown_fixture.host->stop();
    require(shutdown_task->cancelled.load(),
            "HostServer shutdown cancels the active per-viewer helper task");
    shutdown_viewer.reset();
}

void portable_helper_capture_uses_an_isolated_per_viewer_vp9_source() {
    Fixture fixture;
    auto task = std::make_shared<FakeHelperCaptureTask>();
    std::atomic<bool> helper_context_supported{false};
    task->delay_ms = 1500;
    fixture.config.portable_helper_mode = true;
    fixture.config.elevation_state = [] {
        return ElevationState{0, ElevationCode::Available, {}};
    };
    fixture.config.request_elevation = [task, &helper_context_supported](
        const ElevationRequestContext& context) {
        helper_context_supported = context.helper_capture_supported;
        return task;
    };
    fixture.media->moving = true;
    fixture.start();
    auto viewer = fixture.connect();
    elevation_answer(*viewer, 0, ElevationCode::Available);
    auto sibling = fixture.connect(SessionMode::Desktop,
        kPermissionAll & ~kPermissionInput);
    elevation_answer(*sibling, 0, ElevationCode::Available);

    FrameHeader initial;
    std::vector<uint8_t> initial_bytes;
    require(until([&] {
        const auto result = viewer->receive_frame(initial, initial_bytes, 40ms);
        return result.ok() && initial.codec == VideoCodec::H264;
    }), "controller starts on the normal shared display stream");

    require(viewer->request_elevation(51).ok(),
            "controller requests the portable per-viewer capture helper");
    elevation_answer(*viewer, 51, ElevationCode::Pending);
    require(helper_context_supported,
            "portable helper request is scoped to an available primary VP9 stream");
    task->code = ElevationCode::HelperReady;
    elevation_answer(*viewer, 51, ElevationCode::HelperReady);

    require(until([&] { return task->capture_started.load() != 0; }),
            "helper capture RPC runs on its independent capture worker");
    const auto duplicate_started = std::chrono::steady_clock::now();
    require(viewer->request_elevation(52).ok(),
            "controller sends a duplicate while the first helper capture RPC is blocked");
    elevation_answer(*viewer, 52, ElevationCode::Busy);
    require(std::chrono::steady_clock::now() - duplicate_started < 800ms,
            "a slow helper frame does not stall the viewer control loop");

    FrameHeader helper_frame;
    std::vector<uint8_t> helper_bytes;
    require(until([&] {
        const auto result = viewer->receive_frame(helper_frame, helper_bytes, 40ms);
        return result.ok() && helper_frame.codec == VideoCodec::Vp9 && helper_frame.idr;
    }, 6s), "helper BGRA frame is decoded and forwarded as a VP9 IDR");
    require(fixture.media->software_created > 0 && task->frames > 0,
            "helper capture uses the software CPU encoder");

    FrameHeader sibling_frame;
    std::vector<uint8_t> sibling_bytes;
    require(until([&] {
        const auto result = sibling->receive_frame(sibling_frame, sibling_bytes, 40ms);
        return result.ok() && sibling_frame.codec == VideoCodec::H264;
    }), "another viewer keeps its original shared H264 display stream");

    const auto current_viewers = fixture.host->viewers();
    const auto owner = std::find_if(current_viewers.begin(),
        current_viewers.end(), [](const HostViewer& candidate) {
            return candidate.controls_input;
        });
    require(owner != current_viewers.end(),
            "helper controller remains the input owner before revocation");
    const uint64_t owner_id = owner->id;
    fixture.host->set_permissions(owner_id, kPermissionAll & ~kPermissionInput);
    elevation_answer(*viewer, 51, ElevationCode::Denied);
    require(until([&] { return task->cancelled.load(); }),
            "input revocation stops the helper capture task");

    FrameHeader restored;
    std::vector<uint8_t> restored_bytes;
    require(until([&] {
        const auto result = viewer->receive_frame(restored, restored_bytes, 40ms);
        return result.ok() && restored.codec == VideoCodec::H264;
    }, 5s), "revoking the helper restores the viewer's normal display stream");

    sibling.reset();
    viewer.reset();
    fixture.host->stop();
}

void portable_helper_host_shutdown_drains_inflight_capture() {
    Fixture fixture;
    auto task = std::make_shared<FakeHelperCaptureTask>();
    task->delay_ms = 1500;
    fixture.config.portable_helper_mode = true;
    fixture.config.elevation_state = [] {
        return ElevationState{0, ElevationCode::Available, {}};
    };
    fixture.config.request_elevation = [task](const ElevationRequestContext&) {
        return task;
    };
    fixture.media->moving = true;
    fixture.start();
    auto viewer = fixture.connect();
    elevation_answer(*viewer, 0, ElevationCode::Available);
    require(viewer->request_elevation(34).ok(),
            "viewer requests helper before shutdown during capture");
    elevation_answer(*viewer, 34, ElevationCode::Pending);
    task->code = ElevationCode::HelperReady;
    elevation_answer(*viewer, 34, ElevationCode::HelperReady);
    require(until([&] { return task->capture_started.load() != 0; }, 4s),
            "an in-flight helper capture is established before HostServer shutdown");

    fixture.host->stop();
    require(task->cancelled.load(),
            "HostServer shutdown revokes the helper while capture is in flight");
    require(task->capture_finished.load() != 0,
            "HostServer shutdown joins the in-flight helper capture before returning");
    viewer.reset();
}

bool keyframe(QuicSession& viewer,
              std::chrono::milliseconds timeout = 3s);
bool codec_update(QuicSession& viewer, VideoCodec codec);

void portable_helper_capture_failure_restores_the_shared_source() {
    Fixture fixture;
    auto task = std::make_shared<FakeHelperCaptureTask>();
    fixture.config.portable_helper_mode = true;
    fixture.config.elevation_state = [] {
        return ElevationState{0, ElevationCode::Available, {}};
    };
    fixture.config.request_elevation = [task](const ElevationRequestContext&) {
        return task;
    };
    fixture.media->moving = true;
    fixture.start();
    auto viewer = fixture.connect();
    elevation_answer(*viewer, 0, ElevationCode::Available);

    FrameHeader normal_frame;
    std::vector<uint8_t> normal_bytes;
    require(until([&] {
        const auto result = viewer->receive_frame(normal_frame, normal_bytes, 40ms);
        return result.ok() && normal_frame.codec == VideoCodec::H264;
    }), "controller starts on the shared H264 source before helper approval");

    require(viewer->request_elevation(61).ok(),
            "controller requests the per-viewer helper");
    elevation_answer(*viewer, 61, ElevationCode::Pending);
    task->code = ElevationCode::HelperReady;
    elevation_answer(*viewer, 61, ElevationCode::HelperReady);

    FrameHeader helper_frame;
    std::vector<uint8_t> helper_bytes;
    require(until([&] {
        const auto result = viewer->receive_frame(helper_frame, helper_bytes, 40ms);
        return result.ok() && helper_frame.codec == VideoCodec::Vp9 && helper_frame.idr;
    }, 6s), "approved helper frame becomes the per-viewer VP9 source");

    task->fail_next_capture = true;
    ElevationState failed = elevation_answer(*viewer, 61, ElevationCode::Failed);
    require(failed.reason.find("simulated helper Capture RPC failure") !=
                std::string::npos,
            "helper capture RPC failure is reported with its reason");
    require(until([&] { return task->cancelled.load(); }),
            "a failed helper capture retires its authorization task");

    require(codec_update(*viewer, VideoCodec::H264),
            "helper capture failure re-announces the original shared codec");
    require(viewer->request_keyframe().ok(),
            "viewer can request an IDR from the restored shared source");
    require(keyframe(*viewer, 8s),
            "the original capture source resumes after helper failure");
    viewer.reset();
    fixture.host->stop();
}

void portable_helper_manager_capture_failure_propagates_through_host_server() {
    using namespace chast::host;
    struct ManagerFailureState {
        std::mutex mutex;
        HANDLE process = nullptr;
        HANDLE capture_failed_event = nullptr;
        std::shared_ptr<PortableHelperElevatedManagerTask> task;
        bool canonical_arguments = false;
        std::string start_error;
        ~ManagerFailureState() {
            std::lock_guard lock(mutex);
            if (process != nullptr) {
                if (WaitForSingleObject(process, 5000) != WAIT_OBJECT_0) {
                    TerminateProcess(process, ERROR_CANCELLED);
                    (void)WaitForSingleObject(process, 5000);
                }
                CloseHandle(process);
            }
            if (capture_failed_event != nullptr) CloseHandle(capture_failed_event);
        }
    } manager_state;
    Fixture fixture;

    PortableHelperProcessIdentity parent;
    std::string error;
    require(current_portable_helper_process_identity(&parent, &error) &&
                parent.session_id != 0,
            "manager-to-HostServer capture test captures the interactive parent identity");
    const auto executable = executable_path();
    fixture.config.portable_helper_mode = true;
    fixture.config.elevation_state = [] {
        return ElevationState{0, ElevationCode::Available, {}};
    };
    fixture.config.request_elevation = [&manager_state, &parent, &executable](
        const ElevationRequestContext& context) -> std::shared_ptr<IElevationTask> {
        PortableHelperInstanceId instance{};
        PortableHelperConnectionId connection{};
        PortableHelperLocalApprovalGate gate;
        PortableHelperPendingApproval pending;
        PortableHelperLocalApprovalReceipt receipt;
        constexpr uint32_t operations = static_cast<uint32_t>(
            PortableHelperOperation::CaptureFrames);
        std::string start_error;
        if (context.connection_id == 0 ||
            !secure_random(instance.data(), instance.size()) ||
            !secure_random(connection.data(), connection.size()) ||
            !gate.QueueRemoteRequest(instance, connection, parent.session_id,
                                     operations, &pending, &start_error) ||
            !gate.Approve(std::move(pending), operations,
                [](const PortableHelperApprovalRequestView& request,
                   uint32_t approved, std::string*) {
                    return request.windows_session_id != 0 &&
                        request.requested_operations == approved;
                }, &receipt, &start_error)) {
            std::lock_guard lock(manager_state.mutex);
            manager_state.start_error = start_error.empty()
                ? "cannot prepare the isolated manager approval receipt"
                : std::move(start_error);
            return {};
        }

        const std::wstring capture_failure_event_name =
            L"Local\\ChastPortableHelperCaptureFailure_" +
            widen(hex_encode(instance.data(), instance.size()));
        HANDLE capture_failure_event = CreateEventW(
            nullptr, TRUE, FALSE, capture_failure_event_name.c_str());
        if (capture_failure_event == nullptr) {
            std::lock_guard lock(manager_state.mutex);
            manager_state.start_error =
                "cannot create isolated manager capture-failure barrier";
            return {};
        }
        {
            std::lock_guard lock(manager_state.mutex);
            manager_state.capture_failed_event = capture_failure_event;
        }

        auto launcher = PortableHelperElevatedManagerSession::Launcher(
            [&manager_state, &parent, &executable, instance](
                const std::wstring& parameters,
                DWORD& launch_error) -> HANDLE {
                const std::wstring expected = L"--portable-helper-manager " +
                    widen(hex_encode(instance.data(), instance.size())) + L" " +
                    std::to_wstring(parent.process_id) + L" " +
                    std::to_wstring(parent.creation_time);
                {
                    std::lock_guard lock(manager_state.mutex);
                    manager_state.canonical_arguments = parameters == expected;
                }
                if (parameters != expected) {
                    launch_error = ERROR_INVALID_PARAMETER;
                    return nullptr;
                }
                const std::wstring command = L"\"" + executable +
                    L"\" --portable-helper-manager-channel-fail-capture-retry-stop-server " +
                    widen(hex_encode(instance.data(), instance.size())) + L" " +
                    std::to_wstring(parent.process_id) + L" " +
                    std::to_wstring(parent.creation_time);
                std::vector<wchar_t> command_line(command.begin(), command.end());
                command_line.push_back(L'\0');
                STARTUPINFOW startup{sizeof(startup)};
                PROCESS_INFORMATION child{};
                if (!CreateProcessW(executable.c_str(), command_line.data(),
                                    nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                    nullptr, nullptr, &startup, &child)) {
                    launch_error = GetLastError();
                    return nullptr;
                }
                CloseHandle(child.hThread);
                HANDLE retained = nullptr;
                if (!DuplicateHandle(GetCurrentProcess(), child.hProcess,
                                     GetCurrentProcess(), &retained,
                                     SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                                     FALSE, 0)) {
                    launch_error = GetLastError();
                    TerminateProcess(child.hProcess, ERROR_CANCELLED);
                    CloseHandle(child.hProcess);
                    return nullptr;
                }
                {
                    std::lock_guard lock(manager_state.mutex);
                    manager_state.process = retained;
                }
                launch_error = ERROR_SUCCESS;
                return child.hProcess;
            });
        auto manager = PortableHelperElevatedManagerTask::Start(
            std::move(receipt), 5000,
            [connection_id = context.connection_id](std::string* live_error) {
                if (connection_id != 0) return true;
                if (live_error != nullptr)
                    *live_error = "the requesting viewer is no longer live";
                return false;
            }, &start_error, std::move(launcher));
        if (!manager) {
            std::lock_guard lock(manager_state.mutex);
            manager_state.start_error = start_error;
            return {};
        }
        {
            std::lock_guard lock(manager_state.mutex);
            manager_state.task = manager;
        }
        return std::make_shared<ManagerBackedCaptureTask>(std::move(manager));
    };

    fixture.start();
    auto viewer = fixture.connect();
    FrameHeader normal_frame;
    std::vector<uint8_t> normal_bytes;
    require(until([&] {
        const auto result = viewer->receive_frame(normal_frame, normal_bytes, 40ms);
        return result.ok() && normal_frame.codec == VideoCodec::H264;
    }), "viewer begins on the ordinary shared H264 source");
    require(viewer->request_elevation(62).ok(),
            "viewer requests a locally approved helper capture source");
    const auto pending = elevation_answer(*viewer, 62, ElevationCode::Pending);
    const auto ready = elevation_answer(*viewer, 62, ElevationCode::HelperReady);
    const auto failed = elevation_answer(*viewer, 62, ElevationCode::Failed);
    bool canonical_arguments = false;
    std::shared_ptr<PortableHelperElevatedManagerTask> manager;
    HANDLE child_process = nullptr;
    HANDLE capture_failed_event = nullptr;
    std::string start_error;
    {
        std::lock_guard lock(manager_state.mutex);
        canonical_arguments = manager_state.canonical_arguments;
        manager = manager_state.task;
        child_process = manager_state.process;
        capture_failed_event = manager_state.capture_failed_event;
        start_error = manager_state.start_error;
    }
    require(pending.code == ElevationCode::Pending &&
                ready.code == ElevationCode::HelperReady,
            "HostServer exposes readiness only after the real manager IPC WorkerReady exchange");
    require(canonical_arguments && manager != nullptr && child_process != nullptr,
            start_error.empty()
                ? "HostServer launched the isolated manager with canonical scoped arguments"
                : start_error.c_str());
    require(capture_failed_event != nullptr &&
                WaitForSingleObject(capture_failed_event, 5000) == WAIT_OBJECT_0,
            "the authenticated manager child actually executed the injected failing Capture callback");
    require(failed.code == ElevationCode::Failed &&
                failed.reason.find("desktop capture failed") != std::string::npos &&
                !manager->ready(),
            "manager Capture RPC failure reaches the viewer without leaking child diagnostics");

    const DWORD child_exit = WaitForSingleObject(child_process, 5000);
    DWORD child_exit_code = 1;
    const bool child_exit_read = GetExitCodeProcess(child_process, &child_exit_code) != FALSE;
    require(child_exit == WAIT_OBJECT_0 && child_exit_read && child_exit_code == 10,
            "manager child attempts scoped cleanup and exits after the injected capture failure");
    FrameHeader fallback_frame;
    std::vector<uint8_t> fallback_bytes;
    require(until([&] {
        const auto result = viewer->receive_frame(fallback_frame, fallback_bytes, 40ms);
        return result.ok() && fallback_frame.codec == VideoCodec::H264;
    }), "failed helper capture leaves the viewer on its ordinary shared stream");

    manager->cancel();
    viewer.reset();
    fixture.host->stop();
}

int elevation_child(int argc, char** argv) {
    if (argc != 5) return 2;
    std::string error;
    auto child = chast::host::ElevatedChild::receive(chast::host::widen(argv[2]),
        static_cast<DWORD>(std::stoul(argv[3])), std::stoull(argv[4]), &error, false);
    if (!child) { std::fprintf(stderr, "test child: %s\n", error.c_str()); return 3; }
    HostServerConfig config;
    config.settings = child->snapshot.settings;
    config.identity_user_token = child->identity_user_token;
    config.expected_identity_fingerprint = child->snapshot.fingerprint;
    config.serve_once = true;
    config.first_client_timeout_ms = 6000;
    use_empty_clipboard(config);
    auto media = host_test::use_media(config);
    auto server = HostServer::create(config, &error);
    if (!server) { std::fprintf(stderr, "test child create: %s\n", error.c_str()); return 4; }
    server->start();
    if (!child->announce_ready(server->status().fingerprint, &error)) {
        std::fprintf(stderr, "test child ready: %s\n", error.c_str()); return 5;
    }
    server->wait();
    return 0;
}

void portable_helper_protocol() {
    using namespace chast::host;
    PortableHelperMessage message;
    message.type = PortableHelperMessageType::HostSnapshot;
    for (size_t i = 0; i < message.instance_id.size(); ++i)
        message.instance_id[i] = static_cast<uint8_t>(i + 1);
    message.sequence = 1;
    message.request_id = 42;
    message.payload = {0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff};

    std::vector<uint8_t> encoded;
    std::string error;
    require(encode_portable_helper_message(message, &encoded, &error),
            "encode a bounded, versioned helper message");
    require(encoded.size() == kPortableHelperHeaderBytes + message.payload.size(),
            "helper frame has a fixed header and exact payload length");
    PortableHelperMessage decoded;
    require(decode_portable_helper_message(encoded, &decoded, &error) &&
                decoded.type == message.type &&
                decoded.instance_id == message.instance_id &&
                decoded.sequence == message.sequence &&
                decoded.request_id == message.request_id &&
                decoded.payload == message.payload,
            "helper message round-trips without changing its instance or body");

    PortableHelperMessage typed_request = message;
    typed_request.type = PortableHelperMessageType::InputEventRequest;
    typed_request.sequence = 1;
    require(encode_portable_helper_message(typed_request, &encoded, &error) &&
                decode_portable_helper_message(encoded, &decoded, &error) &&
                decoded.type == PortableHelperMessageType::InputEventRequest,
            "versioned IPC framing recognizes the new typed desktop request");

    typed_request.type = PortableHelperMessageType::CaptureFrameChunk;
    typed_request.sequence = 1;
    require(encode_portable_helper_message(typed_request, &encoded, &error) &&
                decode_portable_helper_message(encoded, &decoded, &error) &&
                decoded.type == PortableHelperMessageType::CaptureFrameChunk,
            "versioned IPC framing recognizes bounded capture-frame chunks");

    typed_request.type = PortableHelperMessageType::SessionWorkerStart;
    typed_request.sequence = 1;
    require(encode_portable_helper_message(typed_request, &encoded, &error) &&
                decode_portable_helper_message(encoded, &decoded, &error) &&
                decoded.type == PortableHelperMessageType::SessionWorkerStart,
            "versioned IPC framing recognizes the session-worker start control");
    typed_request.type = PortableHelperMessageType::SessionWorkerStop;
    typed_request.sequence = 1;
    require(encode_portable_helper_message(typed_request, &encoded, &error) &&
                decode_portable_helper_message(encoded, &decoded, &error) &&
                decoded.type == PortableHelperMessageType::SessionWorkerStop,
            "versioned IPC framing recognizes the session-worker stop control");
    typed_request.type = PortableHelperMessageType::ManagerStart;
    typed_request.sequence = 1;
    require(encode_portable_helper_message(typed_request, &encoded, &error) &&
                decode_portable_helper_message(encoded, &decoded, &error) &&
                decoded.type == PortableHelperMessageType::ManagerStart,
            "versioned IPC framing recognizes the elevated-manager start control");
    typed_request.type = PortableHelperMessageType::ManagerReady;
    typed_request.sequence = 1;
    require(encode_portable_helper_message(typed_request, &encoded, &error) &&
                decode_portable_helper_message(encoded, &decoded, &error) &&
                decoded.type == PortableHelperMessageType::ManagerReady,
            "versioned IPC framing recognizes the elevated-manager ready response");
    typed_request.type = PortableHelperMessageType::ManagerStop;
    typed_request.sequence = 1;
    require(encode_portable_helper_message(typed_request, &encoded, &error) &&
                decode_portable_helper_message(encoded, &decoded, &error) &&
                decoded.type == PortableHelperMessageType::ManagerStop,
            "versioned IPC framing recognizes the elevated-manager stop request");
    typed_request.type = PortableHelperMessageType::ManagerStopped;
    typed_request.sequence = 1;
    require(encode_portable_helper_message(typed_request, &encoded, &error) &&
                decode_portable_helper_message(encoded, &decoded, &error) &&
                decoded.type == PortableHelperMessageType::ManagerStopped,
            "versioned IPC framing recognizes the elevated-manager stop result");
    typed_request.type = PortableHelperMessageType::ManagerCaptureFrameRequest;
    typed_request.sequence = 1;
    require(encode_portable_helper_message(typed_request, &encoded, &error) &&
                decode_portable_helper_message(encoded, &decoded, &error) &&
                decoded.type == PortableHelperMessageType::ManagerCaptureFrameRequest,
            "versioned IPC framing recognizes the manager capture RPC");
    typed_request.type = PortableHelperMessageType::ManagerInputEventRequest;
    typed_request.sequence = 1;
    require(encode_portable_helper_message(typed_request, &encoded, &error) &&
                decode_portable_helper_message(encoded, &decoded, &error) &&
                decoded.type == PortableHelperMessageType::ManagerInputEventRequest,
            "versioned IPC framing recognizes the manager input RPC");
    typed_request.type = PortableHelperMessageType::ManagerCaptureFrameResult;
    typed_request.sequence = 1;
    typed_request.payload = {1};
    require(encode_portable_helper_message(typed_request, &encoded, &error) &&
                decode_portable_helper_message(encoded, &decoded, &error) &&
                decoded.type == PortableHelperMessageType::ManagerCaptureFrameResult &&
                decoded.payload == std::vector<uint8_t>{1},
            "versioned IPC framing recognizes the correlated manager capture result");

    PortableHelperSequence sequence(message.instance_id);
    require(sequence.Accept(decoded, &error) && sequence.last_sequence() == 1,
            "helper receive sequence accepts the first frame");
    require(!sequence.Accept(decoded, &error) && sequence.last_sequence() == 1,
            "helper receive sequence rejects a replay without advancing");
    decoded.sequence = 3;
    require(!sequence.Accept(decoded, &error) && sequence.last_sequence() == 1,
            "helper receive sequence rejects a gap without advancing");
    decoded.sequence = 2;
    decoded.instance_id[0] ^= 0xff;
    require(!sequence.Accept(decoded, &error),
            "helper receive sequence rejects a cross-instance frame");

    const auto rejected = [&](std::vector<uint8_t> bytes, const char* reason) {
        PortableHelperMessage output;
        error.clear();
        require(!decode_portable_helper_message(bytes, &output, &error) &&
                    !error.empty(), reason);
    };
    auto bad = encoded;
    bad[0] ^= 0xff;
    rejected(bad, "helper parser rejects an invalid magic value");
    bad = encoded;
    bad[8] = 2;
    rejected(bad, "helper parser rejects an unsupported protocol version");
    bad = encoded;
    bad[12] = 0xff;
    bad[13] = bad[14] = bad[15] = 0;
    rejected(bad, "helper parser rejects an unknown message type");
    bad = encoded;
    bad[12] = 14;
    bad[13] = bad[14] = bad[15] = 0;
    bad[12] = static_cast<uint8_t>(
        static_cast<uint32_t>(PortableHelperMessageType::ManagerCaptureFrameResult) + 1);
    rejected(bad, "helper parser rejects message types beyond the manager RPC table");
    bad = encoded;
    bad[52] = 1;
    rejected(bad, "helper parser rejects unrecognized flags");
    bad = encoded;
    bad.push_back(0);
    rejected(bad, "helper parser rejects trailing bytes");
    bad = encoded;
    bad[48] += 1;
    rejected(bad, "helper parser rejects a payload-length mismatch");
    bad = encoded;
    bad.resize(kPortableHelperHeaderBytes - 1);
    rejected(bad, "helper parser rejects a truncated header");

    message.payload.resize(kPortableHelperMaxPayloadBytes + 1);
    error.clear();
    require(!encode_portable_helper_message(message, &encoded, &error) &&
                encoded.empty() && !error.empty(),
            "helper encoder refuses an over-limit payload");
}

void portable_helper_worker_command_line() {
    using namespace chast::host;
    const std::vector<std::wstring> canonical = {
        L"C:\\ProgramData\\ChastPortableHelper\\chast-host.exe",
        L"--portable-helper-worker",
        L"--portable-helper-instance",
        L"00112233445566778899aabbccddeeff",
        L"--portable-helper-connection",
        L"ffeeddccbbaa99887766554433221100",
        L"--portable-helper-broker-pid",
        L"1234",
        L"--portable-helper-broker-created",
        L"987654321",
    };
    PortableHelperSessionWorkerLaunchArguments parsed;
    std::string error;
    require(parse_portable_helper_session_worker_command_line(
                canonical, &parsed, &error) &&
                parsed.instance_id[0] == 0x00 &&
                parsed.instance_id[1] == 0x11 &&
                parsed.instance_id[15] == 0xff &&
                parsed.connection_id[0] == 0xff &&
                parsed.connection_id[15] == 0x00 &&
                parsed.broker_process_id == 1234 &&
                parsed.broker_creation_time == 987654321,
            "worker CLI parses the launcher's exact canonical instance, connection and broker identity");

    PortableHelperProcessIdentity worker_identity;
    PortableHelperProcessIdentity broker_identity;
    require(!validate_portable_helper_session_worker_process_identity(
                parsed, &worker_identity, &broker_identity, &error) &&
                worker_identity.process_id == 0 && broker_identity.process_id == 0,
            "ordinary test process cannot claim the staged interactive SYSTEM worker identity");

    const auto rejects = [&](std::vector<std::wstring> arguments,
                             const char* description) {
        PortableHelperSessionWorkerLaunchArguments output;
        output.broker_process_id = 99;
        std::string detail;
        require(!parse_portable_helper_session_worker_command_line(
                    arguments, &output, &detail) &&
                    !detail.empty() && output.broker_process_id == 0 &&
                    output.broker_creation_time == 0 &&
                    std::all_of(output.instance_id.begin(),
                                output.instance_id.end(),
                                [](uint8_t value) { return value == 0; }),
                description);
    };

    auto malformed = canonical;
    malformed.pop_back();
    rejects(std::move(malformed),
            "worker CLI rejects a missing broker creation-time argument");
    malformed = canonical;
    malformed.push_back(L"--tray");
    rejects(std::move(malformed),
            "worker CLI rejects trailing switches instead of entering the tray host");
    malformed = canonical;
    malformed[6] = L"--portable-helper-parent-pid";
    rejects(std::move(malformed),
            "worker CLI rejects reordered or unknown switches");
    malformed = canonical;
    malformed[3] = L"00112233445566778899AABBCCDDEEFF";
    rejects(std::move(malformed),
            "worker CLI accepts only the launcher's lowercase hexadecimal identifiers");
    malformed = canonical;
    malformed[5] = L"00000000000000000000000000000000";
    rejects(std::move(malformed),
            "worker CLI rejects an empty per-connection identifier");
    malformed = canonical;
    malformed[7] = L"01234";
    rejects(std::move(malformed),
            "worker CLI rejects noncanonical decimal process IDs");
    malformed = canonical;
    malformed[7] = L"4294967296";
    rejects(std::move(malformed),
            "worker CLI rejects process IDs outside the Win32 range");
    malformed = canonical;
    malformed[9] = L"18446744073709551616";
    rejects(std::move(malformed),
            "worker CLI rejects an overflowing process creation time");
}

void portable_helper_input_cleanup_command_line_and_scope() {
    using namespace chast::host;
    const std::vector<std::wstring> canonical = {
        L"C:\\ProgramData\\ChastPortableHelper\\chast-host.exe",
        L"--portable-helper-cleanup-worker",
        L"--portable-helper-instance",
        L"00112233445566778899aabbccddeeff",
        L"--portable-helper-connection",
        L"ffeeddccbbaa99887766554433221100",
        L"--portable-helper-generation",
        L"35",
        L"--portable-helper-broker-pid",
        L"1234",
        L"--portable-helper-broker-created",
        L"987654321",
    };
    PortableHelperInputCleanupLaunchArguments parsed;
    std::string error;
    require(parse_portable_helper_input_cleanup_command_line(
                canonical, &parsed, &error) && parsed.generation == 35 &&
                parsed.broker_process_id == 1234 &&
                parsed.broker_creation_time == 987654321,
            "cleanup CLI accepts only its canonical scope and broker identity arguments");

    const auto rejects = [&](std::vector<std::wstring> arguments,
                             const char* description) {
        PortableHelperInputCleanupLaunchArguments output;
        output.generation = 88;
        std::string detail;
        require(!parse_portable_helper_input_cleanup_command_line(
                    arguments, &output, &detail) && !detail.empty() &&
                    output.generation == 0 && output.broker_process_id == 0,
                description);
    };
    auto malformed = canonical;
    malformed[7] = L"035";
    rejects(std::move(malformed),
            "cleanup CLI rejects noncanonical generation values");
    malformed = canonical;
    malformed.push_back(L"--tray");
    rejects(std::move(malformed),
            "cleanup CLI rejects trailing switches instead of entering the host");

    PortableHelperInputJournalScope scope;
    scope.instance_id = parsed.instance_id;
    scope.connection_id = parsed.connection_id;
    scope.windows_session_id = 7;
    scope.generation = parsed.generation;
    PortableHelperMessage request;
    require(make_portable_helper_input_cleanup_request(
                scope, scope.generation, &request, &error) &&
                validate_portable_helper_input_cleanup_request(
                    request, scope, &error),
            "cleanup IPC request round-trips the exact instance/connection/session/generation scope");
    auto tampered = request;
    ++tampered.request_id;
    require(!validate_portable_helper_input_cleanup_request(
                tampered, scope, &error),
            "cleanup IPC rejects a replay or request ID outside its generation");
    tampered = request;
    tampered.payload[20] ^= 1;
    require(!validate_portable_helper_input_cleanup_request(
                tampered, scope, &error),
            "cleanup IPC rejects a payload whose generation differs from the journal");
    PortableHelperServiceSpec recorded_spec;
    PortableHelperProcessIdentity worker_identity, broker_identity;
    require(!validate_portable_helper_input_cleanup_process_identity(
                parsed, &recorded_spec, &worker_identity, &broker_identity,
                &error) && worker_identity.process_id == 0 &&
                broker_identity.process_id == 0,
            "ordinary test process cannot claim the staged SYSTEM cleanup identity");
}

void portable_helper_input_journal() {
    using namespace chast::host;
    PortableHelperInputJournalScope scope;
    scope.instance_id[0] = 0x41;
    scope.connection_id[0] = 0x92;
    scope.windows_session_id = 7;
    scope.generation = 12;
    std::string error;
    PortableHelperInputJournalImage durable;
    int persist_calls = 0;
    bool fail_next_persist = false;
    const auto persist = [&](const PortableHelperInputJournalImage& image,
                             std::string* persist_error) {
        ++persist_calls;
        if (fail_next_persist) {
            fail_next_persist = false;
            if (persist_error != nullptr) *persist_error = "injected store failure";
            return false;
        }
        durable = image;
        return true;
    };
    const auto key_intent = [](uint64_t sequence, bool down) {
        chast::InputSideEffectIntent intent;
        intent.sequence = sequence;
        intent.api = chast::InputSideEffectApi::SendInput;
        intent.input_desktop_name = "Default";
        INPUT input{};
        input.type = INPUT_KEYBOARD;
        input.ki.wVk = 'A';
        input.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
        intent.inputs.push_back(input);
        return intent;
    };
    const auto result_for = [](const chast::InputSideEffectIntent& intent,
                               bool succeeded, uint32_t last_error = ERROR_SUCCESS) {
        return chast::InputSideEffectResult{
            intent.sequence, intent.api, succeeded ? 1u : 0u,
            last_error, succeeded};
    };

    PortableHelperInputJournal journal(scope, persist);
    require(journal.Initialize(&error) && !durable.pending,
            "input journal creates an initial empty generation record");
    const auto down = key_intent(1, true);
    require(journal.Prepare(down, &error) && durable.pending &&
                durable.pending_sequence == 1 && durable.committed.keys.empty() &&
                durable.possible.keys.size() == 1,
            "key-down write-ahead state is durable before the OS call");
    std::vector<uint8_t> encoded;
    PortableHelperInputJournalImage decoded;
    require(encode_portable_helper_input_journal(durable, &encoded, &error) &&
                decode_portable_helper_input_journal(encoded, &decoded, &error) &&
                decoded.pending && decoded.scope.generation == scope.generation &&
                decoded.possible.keys.size() == 1,
            "journal wire image round-trips a crash-window pending key");
    auto corrupted = encoded;
    corrupted[0] ^= 0x01;
    require(!decode_portable_helper_input_journal(corrupted, &decoded, &error),
            "journal decoder rejects an invalid magic value");
    corrupted = encoded;
    corrupted[83] = 1;
    require(!decode_portable_helper_input_journal(corrupted, &decoded, &error),
            "journal decoder rejects nonzero reserved header bytes");
    corrupted = encoded;
    corrupted.push_back(0);
    require(!decode_portable_helper_input_journal(corrupted, &decoded, &error),
            "journal decoder rejects trailing unframed bytes");

    PortableHelperInputJournal recovered(scope,
        [](const PortableHelperInputJournalImage&, std::string*) { return true; });
    require(recovered.Restore(durable, &error) &&
                recovered.has_pending_operation() &&
                !recovered.Prepare(key_intent(2, false), &error),
            "recovery never resumes an unresolved OS input operation");
    require(recovered.MarkReleased(&error) && !recovered.has_pending_operation() &&
                recovered.image().committed.keys.empty() &&
                !recovered.Prepare(key_intent(2, false), &error),
            "independent cleanup may clear a pending journal and terminally close its generation");
    require(encode_portable_helper_input_journal(recovered.image(), &encoded,
                                                 &error) &&
                decode_portable_helper_input_journal(encoded, &decoded, &error) &&
                decoded.released && !decoded.pending &&
                decoded.committed.keys.empty() && decoded.possible.keys.empty(),
            "journal v3 round-trips a durable released-generation tombstone");
    PortableHelperInputJournal released_recovery(scope,
        [](const PortableHelperInputJournalImage&, std::string*) { return true; });
    require(released_recovery.Restore(decoded, &error) &&
                released_recovery.recovery_only() &&
                !released_recovery.Prepare(key_intent(2, false), &error) &&
                released_recovery.MarkReleased(&error),
            "restoring a released generation stays terminal and is idempotently cleanable");

    const auto mismatched = result_for(down, true);
    auto wrong_sequence = mismatched;
    ++wrong_sequence.sequence;
    require(!journal.Complete(wrong_sequence, &error) &&
                journal.has_pending_operation(),
            "journal rejects a duplicate or out-of-order API result");
    require(journal.Complete(mismatched, &error) && !durable.pending &&
                durable.last_sequence == 1 && durable.committed.keys.size() == 1,
            "successful key-down result commits its held state");
    const auto up = key_intent(2, false);
    PortableHelperInputJournal recovered_committed(scope,
        [](const PortableHelperInputJournalImage&, std::string*) { return true; });
    require(recovered_committed.Restore(journal.image(), &error) &&
                recovered_committed.recovery_only() &&
                !recovered_committed.Prepare(up, &error),
            "recovery cannot resume injection from a committed but held key state");
    auto wrong_desktop_up = up;
    wrong_desktop_up.input_desktop_name = "Winlogon";
    require(!journal.Prepare(wrong_desktop_up, &error) &&
                !durable.pending &&
                durable.input_desktop_name == "Default",
            "a desktop transition cannot release an old desktop's held key state");
    require(journal.Prepare(up, &error) && durable.pending &&
                durable.possible.keys.size() == 1 &&
                journal.Complete(result_for(up, true), &error) &&
                durable.committed.keys.empty() &&
                durable.input_desktop_name.empty(),
            "key-up is write-ahead recorded before the committed state is cleared");
    auto new_desktop_down = key_intent(3, true);
    new_desktop_down.input_desktop_name = "Winlogon";
    require(journal.Prepare(new_desktop_down, &error) &&
                journal.Complete(result_for(new_desktop_down, true), &error) &&
                durable.input_desktop_name == "Winlogon",
            "an empty generation may bind new state to the newly active desktop");
    require(!journal.Complete(result_for(up, true), &error),
            "a completed API result cannot be replayed");

    PortableHelperInputJournalScope failed_scope = scope;
    ++failed_scope.generation;
    PortableHelperInputJournalImage failed_durable;
    PortableHelperInputJournal failed_journal(failed_scope,
        [&](const PortableHelperInputJournalImage& image, std::string*) {
            failed_durable = image;
            return true;
        });
    require(failed_journal.Initialize(&error), "initialize failure-window journal");
    const auto uncertain_down = key_intent(1, true);
    require(failed_journal.Prepare(uncertain_down, &error),
            "prepare possible key state before simulating an API failure");
    require(!failed_journal.Complete(
                result_for(uncertain_down, false, ERROR_ACCESS_DENIED), &error) &&
                failed_durable.pending && failed_durable.possible.keys.size() == 1,
            "failed API result retains the conservative recovery record");
    require(failed_journal.MarkReleased(&error) && !failed_durable.pending &&
                failed_durable.possible.keys.empty(),
            "confirmed external release durably clears uncertain held state");

    PortableHelperInputJournalScope store_scope = scope;
    store_scope.generation += 2;
    PortableHelperInputJournalImage store_durable;
    bool store_failure = false;
    PortableHelperInputJournal store_journal(store_scope,
        [&](const PortableHelperInputJournalImage& image, std::string* store_error) {
            if (store_failure) {
                store_failure = false;
                if (store_error != nullptr) *store_error = "injected persistence failure";
                return false;
            }
            store_durable = image;
            return true;
        });
    require(store_journal.Initialize(&error), "initialize persistence-failure journal");
    const auto store_down = key_intent(1, true);
    store_failure = true;
    require(!store_journal.Prepare(store_down, &error) &&
                !store_journal.has_pending_operation() && !store_durable.pending,
            "prepare persistence failure vetoes the OS operation");
    require(store_journal.Prepare(store_down, &error),
            "prepare can proceed after a proven pre-call persistence failure");
    store_failure = true;
    require(!store_journal.Complete(result_for(store_down, true), &error) &&
                store_durable.pending && store_journal.has_pending_operation(),
            "result persistence failure preserves write-ahead recovery data");
    require(store_journal.MarkReleased(&error) && !store_durable.pending,
            "external cleanup resolves a result-persistence failure");

    PortableHelperInputJournalScope stateless_scope = scope;
    stateless_scope.generation += 3;
    PortableHelperInputJournalImage stateless_durable;
    int stateless_persist_calls = 0;
    PortableHelperInputJournal stateless_journal(stateless_scope,
        [&](const PortableHelperInputJournalImage& image, std::string*) {
            ++stateless_persist_calls;
            stateless_durable = image;
            return true;
        });
    require(stateless_journal.Initialize(&error), "initialize stateless journal");
    const int initial_persist_calls = stateless_persist_calls;
    chast::InputSideEffectIntent motion;
    motion.sequence = 1;
    motion.inputs.resize(1);
    motion.inputs[0].type = INPUT_MOUSE;
    motion.inputs[0].mi.dwFlags = MOUSEEVENTF_MOVE;
    require(stateless_journal.Prepare(motion, &error) &&
                stateless_journal.Complete(result_for(motion, true), &error) &&
                stateless_persist_calls == initial_persist_calls,
            "stateless mouse motion avoids unnecessary journal writes");

    PortableHelperInputJournalScope touch_scope = scope;
    touch_scope.generation += 4;
    PortableHelperInputJournalImage touch_durable;
    PortableHelperInputJournal touch_journal(touch_scope,
        [&](const PortableHelperInputJournalImage& image, std::string*) {
            touch_durable = image;
            return true;
        });
    require(touch_journal.Initialize(&error), "initialize touch journal");
    const auto touch_intent = [&](uint64_t sequence, DWORD flags, int32_t x) {
        chast::InputSideEffectIntent intent;
        intent.sequence = sequence;
        intent.api = chast::InputSideEffectApi::InjectTouchInput;
        intent.input_desktop_name = "Default";
        POINTER_TOUCH_INFO touch{};
        touch.pointerInfo.pointerType = PT_TOUCH;
        touch.pointerInfo.pointerId = 0;
        touch.pointerInfo.pointerFlags = flags;
        touch.pointerInfo.ptPixelLocation.x = x;
        touch.pointerInfo.ptPixelLocation.y = 50;
        intent.touch_contacts.push_back(touch);
        return intent;
    };
    const auto touch_down = touch_intent(1, POINTER_FLAG_DOWN |
        POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT, 10);
    require(touch_journal.Prepare(touch_down, &error) &&
                touch_journal.Complete(result_for(touch_down, true), &error) &&
                touch_durable.committed.touches.size() == 1,
            "touch down persists an active contact");
    const auto touch_up = touch_intent(2, POINTER_FLAG_UP, 10);
    require(touch_journal.Prepare(touch_up, &error) &&
                touch_journal.Complete(result_for(touch_up, true), &error) &&
                touch_durable.committed.touches.empty(),
            "touch up clears only the acknowledged contact");

    PortableHelperInputJournalScope pen_scope = scope;
    pen_scope.generation += 5;
    PortableHelperInputJournalImage pen_durable;
    PortableHelperInputJournal pen_journal(pen_scope,
        [&](const PortableHelperInputJournalImage& image, std::string*) {
            pen_durable = image;
            return true;
        });
    require(pen_journal.Initialize(&error), "initialize pen journal");
    const auto pen_intent = [](uint64_t sequence, DWORD flags) {
        chast::InputSideEffectIntent intent;
        intent.sequence = sequence;
        intent.api = chast::InputSideEffectApi::InjectSyntheticPointerInput;
        intent.input_desktop_name = "Default";
        POINTER_TYPE_INFO pointer{};
        pointer.type = PT_PEN;
        pointer.penInfo.pointerInfo.pointerType = PT_PEN;
        pointer.penInfo.pointerInfo.pointerId = 0;
        pointer.penInfo.pointerInfo.pointerFlags = flags;
        pointer.penInfo.pointerInfo.ptPixelLocation.x = 20;
        pointer.penInfo.pointerInfo.ptPixelLocation.y = 30;
        intent.pointer_inputs.push_back(pointer);
        return intent;
    };
    const auto pen_down = pen_intent(1, POINTER_FLAG_DOWN |
        POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT);
    const auto pen_up = pen_intent(2, POINTER_FLAG_UP);
    require(pen_journal.Prepare(pen_down, &error) &&
                pen_journal.Complete(result_for(pen_down, true), &error) &&
                pen_durable.committed.pen_down &&
                pen_journal.Prepare(pen_up, &error) &&
                pen_journal.Complete(result_for(pen_up, true), &error) &&
                !pen_durable.committed.pen_down,
            "pen down/up state transitions round-trip through the journal");
    require(persist_calls > 0, "input journal persistence seam was exercised");
}

void portable_helper_input_cleanup_plan() {
    using namespace chast::host;
    PortableHelperInputJournalScope scope;
    scope.instance_id[0] = 0x44;
    scope.connection_id[0] = 0x77;
    scope.windows_session_id = 7;
    scope.generation = 31;

    PortableHelperInputJournalImage image;
    image.scope = scope;
    image.input_desktop_name = "Default";
    image.last_sequence = 9;
    image.committed.mouse_buttons = chast::kMouseLeft | chast::kMouseBack;
    image.committed.keys.push_back(
        PortableHelperJournalKey{0, 0x1D,
            KEYEVENTF_SCANCODE | KEYEVENTF_EXTENDEDKEY, 0,
            chast::kInputInjectionTag});
    image.committed.touches.push_back(
        PortableHelperJournalTouch{2, 123, 456, 512});
    image.committed.pen_down = true;
    image.committed.pen = PortableHelperJournalPen{
        200, 300, 700, PEN_FLAG_BARREL, 12, -8};
    image.possible = image.committed;

    PortableHelperInputCleanupPlan plan;
    std::string error;
    require(make_portable_helper_input_cleanup_plan(scope, image, &plan,
                                                     &error),
            "build an exact release plan from the journal's possible state");
    require(plan.input_desktop_name == "Default" &&
                plan.mouse_buttons_up.size() == 2 &&
                plan.touch_contacts_up.size() == 1 && plan.pen_up &&
                plan.keys_up.size() == 1,
            "cleanup plan includes only journal-owned keyboard and pointer state");
    require(plan.mouse_buttons_up[0].mi.dwFlags == MOUSEEVENTF_LEFTUP &&
                plan.mouse_buttons_up[1].mi.dwFlags == MOUSEEVENTF_XUP &&
                plan.mouse_buttons_up[1].mi.mouseData == XBUTTON1 &&
                plan.touch_contacts_up[0].pointerInfo.pointerId == 2 &&
                plan.touch_contacts_up[0].pointerInfo.pointerFlags ==
                    (POINTER_FLAG_UP | POINTER_FLAG_CANCELED) &&
                plan.pen.x == 200 && plan.pen.pressure == 700 &&
                plan.keys_up[0].ki.wVk == 0 &&
                plan.keys_up[0].ki.wScan == 0x1D &&
                plan.keys_up[0].ki.dwFlags ==
                    (KEYEVENTF_SCANCODE | KEYEVENTF_EXTENDEDKEY |
                     KEYEVENTF_KEYUP),
            "cleanup actions preserve exact buttons, pointer IDs and scan-code identity");

    const auto rejects_execution = [](PortableHelperInputCleanupPlan malformed,
                                      const char* description) {
        std::string execution_error;
        require(!execute_portable_helper_input_cleanup_plan(
                    malformed, &execution_error) && !execution_error.empty(),
                description);
    };
    auto malformed_plan = plan;
    malformed_plan.keys_up[0].ki.dwFlags &= ~KEYEVENTF_KEYUP;
    rejects_execution(std::move(malformed_plan),
        "cleanup executor rejects a keyboard down event before touching the desktop");
    malformed_plan = plan;
    malformed_plan.keys_up[0].ki.dwExtraInfo = 0;
    rejects_execution(std::move(malformed_plan),
        "cleanup executor rejects a key release without this injector's tag");
    malformed_plan = plan;
    malformed_plan.mouse_buttons_up[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    rejects_execution(std::move(malformed_plan),
        "cleanup executor rejects a mouse down event before touching the desktop");
    malformed_plan = plan;
    malformed_plan.mouse_buttons_up[0].mi.dwExtraInfo = 1;
    rejects_execution(std::move(malformed_plan),
        "cleanup executor rejects mouse metadata outside the journal release shape");
    malformed_plan = plan;
    malformed_plan.touch_contacts_up[0].pointerInfo.pointerFlags = POINTER_FLAG_DOWN;
    rejects_execution(std::move(malformed_plan),
        "cleanup executor rejects a touch down event before touching the desktop");
    malformed_plan = plan;
    malformed_plan.touch_contacts_up[0].pointerInfo.dwKeyStates = 1;
    rejects_execution(std::move(malformed_plan),
        "cleanup executor rejects unjournaled touch pointer state");
    malformed_plan = plan;
    malformed_plan.keys_up.push_back(malformed_plan.keys_up.front());
    rejects_execution(std::move(malformed_plan),
        "cleanup executor rejects duplicate keyboard releases");
    malformed_plan = plan;
    malformed_plan.pen.pressure = 1025;
    rejects_execution(std::move(malformed_plan),
        "cleanup executor rejects out-of-range pen state before touching the desktop");

    PortableHelperInputJournalScope wrong_scope = scope;
    ++wrong_scope.generation;
    require(!make_portable_helper_input_cleanup_plan(
                wrong_scope, image, &plan, &error),
            "cleanup plan refuses a journal from another connection generation");
    image.possible.keys.front().extra_info = 0;
    image.committed.keys.front().extra_info = 0;
    require(!make_portable_helper_input_cleanup_plan(scope, image, &plan,
                                                      &error),
            "cleanup plan refuses an untagged key that may not belong to this injector");
    image.possible.keys.front().extra_info = chast::kInputInjectionTag;
    image.committed.keys.front().extra_info = chast::kInputInjectionTag;
    image.input_desktop_name = "Winlogon";
    require(make_portable_helper_input_cleanup_plan(scope, image, &plan,
                                                    &error) &&
                plan.input_desktop_name == "Winlogon",
            "recovery plan binds every release to its original input desktop");
}

void portable_helper_input_journal_file_store() {
    using namespace chast::host;
    if (!process_can_harden_machine_state()) {
        std::printf("skip protected input journal files (elevated admin or SYSTEM token required)\n");
        return;
    }

    const auto directory = std::filesystem::temp_directory_path() /
        ("chast-input-journal-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()));
    struct DirectoryCleanup final {
        std::filesystem::path path;
        ~DirectoryCleanup() {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    } cleanup{directory};
    std::string error;
    require(chast::harden_machine_state_directory(directory.wstring(), &error),
            "create and harden an isolated input journal directory");

    PortableHelperInputJournalScope scope;
    scope.instance_id[0] = 0x51;
    scope.connection_id[0] = 0xA4;
    scope.windows_session_id = 9;
    scope.generation = 25;
    auto store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        scope, directory.wstring(), &error);
    require(store != nullptr, "open a scoped store in the protected test directory");
    if (!store) return;
    const std::wstring record_path = store->record_path();

    auto journal = std::make_unique<PortableHelperInputJournal>(scope,
        [&store](const PortableHelperInputJournalImage& image,
                 std::string* persist_error) {
            return store->Persist(image, persist_error);
        });
    require(journal->Initialize(&error) && std::filesystem::exists(record_path),
            "initialize atomically creates the first empty on-disk generation");
    PortableHelperInputJournalImage loaded;
    bool found = false;
    require(store->Load(&loaded, &found, &error) && found && !loaded.pending,
            "load validates and decodes the protected initial image");

    auto competing_store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        scope, directory.wstring(), &error);
    PortableHelperInputJournalImage fresh;
    fresh.scope = scope;
    require(competing_store != nullptr &&
                !competing_store->Persist(fresh, &error),
            "a fresh store refuses to overwrite an existing generation record");
    competing_store.reset();

    chast::InputSideEffectIntent key_down;
    key_down.sequence = 1;
    key_down.api = chast::InputSideEffectApi::SendInput;
    key_down.input_desktop_name = "Default";
    INPUT key{};
    key.type = INPUT_KEYBOARD;
    key.ki.wVk = 'B';
    key_down.inputs.push_back(key);
    require(journal->Prepare(key_down, &error),
            "flush a write-ahead possible key state to the protected file");
    journal.reset();
    store.reset();

    store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        scope, directory.wstring(), &error);
    require(store != nullptr, "reopen the store after simulating a worker crash");
    if (!store) return;
    require(store->Load(&loaded, &found, &error) && found && loaded.pending &&
                loaded.pending_sequence == 1 && loaded.possible.keys.size() == 1,
            "restart recovers the durable pending state without resuming injection");
    PortableHelperInputJournal recovered(scope,
        [&store](const PortableHelperInputJournalImage& image,
                 std::string* persist_error) {
            return store->Persist(image, persist_error);
        });
    require(recovered.Restore(loaded, &error) &&
                store->ResumeLoadedRecord(recovered, &error) &&
                !recovered.Prepare(key_down, &error),
            "restored pending generation is recovery-only and remains closed to new input");
    require(recovered.MarkReleased(&error) &&
                store->Load(&loaded, &found, &error) && found &&
                loaded.released && !loaded.pending &&
                loaded.committed.keys.empty() && loaded.possible.keys.empty(),
            "confirmed external cleanup atomically persists a released tombstone");
    PortableHelperInputJournal released_recovery(scope,
        [&store](const PortableHelperInputJournalImage& image,
                 std::string* persist_error) {
            return store->Persist(image, persist_error);
        });
    require(released_recovery.Restore(loaded, &error) &&
                store->ResumeLoadedRecord(released_recovery, &error) &&
                !released_recovery.Prepare(key_down, &error),
            "recovered released file record cannot reactivate its generation");
    store.reset();
    auto released_replay_store =
        chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
            scope, directory.wstring(), &error);
    fresh = {};
    fresh.scope = scope;
    require(released_replay_store != nullptr &&
                !released_replay_store->Persist(fresh, &error),
            "a new store cannot replace a released tombstone with a fresh generation");

    PortableHelperInputJournalScope cleanup_scope = scope;
    cleanup_scope.generation += 10;
    auto cleanup_store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        cleanup_scope, directory.wstring(), &error);
    require(cleanup_store != nullptr,
            "open a separate generation for cleanup transaction recovery");
    if (!cleanup_store) return;
    auto cleanup_journal = std::make_unique<PortableHelperInputJournal>(
        cleanup_scope,
        [&cleanup_store](const PortableHelperInputJournalImage& image,
                         std::string* persist_error) {
          return cleanup_store->Persist(image, persist_error);
        });
    require(cleanup_journal->Initialize(&error),
            "initialize the generation before simulating worker input");
    chast::InputSideEffectIntent cleanup_key_down;
    cleanup_key_down.sequence = 1;
    cleanup_key_down.api = chast::InputSideEffectApi::SendInput;
    cleanup_key_down.input_desktop_name = "Default";
    INPUT cleanup_key{};
    cleanup_key.type = INPUT_KEYBOARD;
    cleanup_key.ki.wVk = 'C';
    cleanup_key.ki.dwExtraInfo = chast::kInputInjectionTag;
    cleanup_key_down.inputs.push_back(cleanup_key);
    const chast::InputSideEffectResult cleanup_key_result{
        1, chast::InputSideEffectApi::SendInput, 1, ERROR_SUCCESS, true};
    require(cleanup_journal->Prepare(cleanup_key_down, &error) &&
                cleanup_journal->Complete(cleanup_key_result, &error),
            "persist a held key before cleanup executor recovery");
    cleanup_journal.reset();
    cleanup_store.reset();

    cleanup_store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        cleanup_scope, directory.wstring(), &error);
    require(cleanup_store != nullptr,
            "reopen the durable generation for independent cleanup");
    if (!cleanup_store) return;
    unsigned cleanup_attempts = 0;
    unsigned cleanup_effects = 0;
    HANDLE block_tombstone_commit = INVALID_HANDLE_VALUE;
    const PortableHelperAuthenticatedInputCleanupExecutor cleanup_executor =
        [&cleanup_attempts, &cleanup_effects, &block_tombstone_commit,
         &cleanup_store](const PortableHelperInputJournalScope& executor_scope,
                         const PortableHelperInputJournalImage& executor_image,
                         std::string* executor_error) {
          ++cleanup_attempts;
          if (executor_scope.generation != 35 ||
              executor_image.possible.keys.size() != 1 ||
              executor_image.input_desktop_name != "Default") {
            if (executor_error != nullptr)
              *executor_error = "cleanup request scope/state mismatch";
            return false;
          }
          if (cleanup_attempts == 1) {
            if (executor_error != nullptr)
              *executor_error = "simulated cleanup process interruption";
            return false;
          }
          // Simulate the external release succeeding while a reader keeps the
          // old journal image open without FILE_SHARE_DELETE. The subsequent
          // atomic tombstone replacement must fail and leave the old image
          // retryable.
          ++cleanup_effects;
          if (cleanup_attempts == 2) {
            block_tombstone_commit = CreateFileW(
                cleanup_store->record_path().c_str(), GENERIC_READ,
                FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (block_tombstone_commit == INVALID_HANDLE_VALUE) {
              if (executor_error != nullptr)
                *executor_error = "cannot hold the journal image for failure injection";
              return false;
            }
          }
          return true;
        };
    require(!recover_portable_helper_input_journal(
                cleanup_scope, *cleanup_store, cleanup_executor, &error) &&
                cleanup_store->Load(&loaded, &found, &error) && found &&
                !loaded.released && loaded.possible.keys.size() == 1,
            "failed cleanup keeps the durable possible state for retry");
    std::string tombstone_error;
    const bool tombstone_recovery_succeeded =
        recover_portable_helper_input_journal(
            cleanup_scope, *cleanup_store, cleanup_executor,
            &tombstone_error);
    const bool tombstone_state_loaded =
        cleanup_store->Load(&loaded, &found, &error) && found;
    const bool tombstone_write_failed = !tombstone_recovery_succeeded &&
        tombstone_error.find("atomically install input journal image") !=
            std::string::npos && tombstone_state_loaded && !loaded.released &&
        loaded.possible.keys.size() == 1 && cleanup_attempts == 2 &&
        cleanup_effects == 1 &&
        block_tombstone_commit != INVALID_HANDLE_VALUE;
    if (block_tombstone_commit != INVALID_HANDLE_VALUE) {
      CloseHandle(block_tombstone_commit);
      block_tombstone_commit = INVALID_HANDLE_VALUE;
    }
    require(tombstone_write_failed,
            "a successful release with a blocked tombstone write retains possible state for retry");
    require(recover_portable_helper_input_journal(
                cleanup_scope, *cleanup_store, cleanup_executor, &error) &&
                cleanup_store->Load(&loaded, &found, &error) && found &&
                loaded.released && loaded.possible.keys.empty() &&
                cleanup_attempts == 3 && cleanup_effects == 2,
            "retry repeats the idempotent release and persists the released tombstone");
    require(recover_portable_helper_input_journal(
                cleanup_scope, *cleanup_store, cleanup_executor, &error) &&
                cleanup_attempts == 3 && cleanup_effects == 2,
            "a retry after a lost ACK skips cleanup when the released tombstone is durable");

    PortableHelperInputJournalScope live_scope = scope;
    live_scope.generation += 2;
    auto live_store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        live_scope, directory.wstring(), &error);
    require(live_store != nullptr, "open an isolated generation for observer integration");
    if (!live_store) return;
    auto live_journal = std::make_unique<PortableHelperInputJournal>(live_scope,
        [&live_store](const PortableHelperInputJournalImage& image,
                      std::string* persist_error) {
            return live_store->Persist(image, persist_error);
        });
    require(live_journal->Initialize(&error),
            "initialize the journal used by the dry-run input observer");
    InputSideEffectObserver observer;
    observer.prepare = [journal = live_journal.get()](
        const InputSideEffectIntent& intent) {
      std::string observer_error;
      return journal->Prepare(intent, &observer_error);
    };
    observer.complete = [journal = live_journal.get()](
        const InputSideEffectResult& result) {
      std::string observer_error;
      return journal->Complete(result, &observer_error);
    };
    auto dry_run_injector = InputInjector::create(
        true, &error, {}, {}, {}, {}, std::move(observer));
    require(dry_run_injector != nullptr,
            "create a dry-run injector wired to durable journal callbacks");
    if (!dry_run_injector) return;
    InputEvent dry_down;
    dry_down.kind = InputKind::Key;
    dry_down.key = {KeyAction::Down, 0x04};
    InputEvent dry_up = dry_down;
    dry_up.key.action = KeyAction::Up;
    require(dry_run_injector->submit_and_wait(dry_down) &&
                live_store->Load(&loaded, &found, &error) && found &&
                loaded.committed.keys.size() == 1 &&
                dry_run_injector->submit_and_wait(dry_up) &&
                live_store->Load(&loaded, &found, &error) && found &&
                loaded.committed.keys.empty(),
            "InputInjector prepare/result callbacks persist key-down and key-up without desktop input");
    dry_run_injector->stop();
    dry_run_injector.reset();

    PortableHelperInputJournalScope corrupt_scope = scope;
    ++corrupt_scope.generation;
    auto corrupt_store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        corrupt_scope, directory.wstring(), &error);
    PortableHelperInputJournalImage corrupt_initial;
    corrupt_initial.scope = corrupt_scope;
    require(corrupt_store != nullptr &&
                corrupt_store->Persist(corrupt_initial, &error),
            "create a separate generation for on-disk corruption checks");
    const std::wstring corrupt_path = corrupt_store->record_path();
    corrupt_store.reset();
    {
        HANDLE file = CreateFileW(corrupt_path.c_str(), GENERIC_WRITE,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
        DWORD written = 0;
        const uint8_t invalid_magic = 0;
        const bool corrupted = file != INVALID_HANDLE_VALUE &&
            WriteFile(file, &invalid_magic, sizeof(invalid_magic), &written, nullptr) &&
            written == sizeof(invalid_magic) && FlushFileBuffers(file);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        require(corrupted, "corrupt an isolated journal record for fail-closed coverage");
    }
    corrupt_store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        corrupt_scope, directory.wstring(), &error);
    require(corrupt_store != nullptr &&
                !corrupt_store->Load(&loaded, &found, &error),
            "on-disk malformed journal data is rejected instead of reset");

    const auto teardown_directory = directory / "instance-teardown";
    require(CreateDirectoryW(teardown_directory.c_str(), nullptr) != FALSE &&
                chast::harden_machine_state_directory(
                    teardown_directory.wstring(), &error),
            "create a separate protected directory for released journal teardown");
    PortableHelperInputJournalScope teardown_held = scope;
    teardown_held.connection_id[0] = 0xB1;
    teardown_held.generation = 41;
    PortableHelperInputJournalScope teardown_idle = teardown_held;
    teardown_idle.connection_id[0] = 0xB2;
    teardown_idle.generation = 42;
    const auto create_generation = [&](
        const PortableHelperInputJournalScope& generation_scope,
        bool leave_possible_key) {
      auto generation_store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
          generation_scope, teardown_directory.wstring(), &error);
      if (!generation_store) return false;
      auto generation_journal = std::make_unique<PortableHelperInputJournal>(
          generation_scope,
          [&generation_store](const PortableHelperInputJournalImage& image,
                              std::string* persist_error) {
            return generation_store->Persist(image, persist_error);
          });
      if (!generation_journal->Initialize(&error)) return false;
      if (leave_possible_key) {
        chast::InputSideEffectIntent intent;
        intent.sequence = 1;
        intent.api = chast::InputSideEffectApi::SendInput;
        intent.input_desktop_name = "Default";
        INPUT input{};
        input.type = INPUT_KEYBOARD;
        input.ki.wVk = 'D';
        input.ki.dwExtraInfo = chast::kInputInjectionTag;
        intent.inputs.push_back(input);
        if (!generation_journal->Prepare(intent, &error)) return false;
      }
      generation_journal.reset();
      generation_store.reset();
      return true;
    };
    require(create_generation(teardown_held, true) &&
                create_generation(teardown_idle, false),
            "create held and idle generations before instance teardown");
    require(!chast::host::detail::remove_released_portable_helper_input_journals_for_test(
                scope.instance_id, teardown_directory.wstring(), &error),
            "instance teardown refuses to delete any journal while a generation is not released");
    const auto release_generation = [&] (
        const PortableHelperInputJournalScope& generation_scope) {
      auto generation_store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
          generation_scope, teardown_directory.wstring(), &error);
      if (!generation_store) return false;
      return recover_portable_helper_input_journal(
          generation_scope, *generation_store,
          [](const PortableHelperInputJournalScope&,
             const PortableHelperInputJournalImage&, std::string*) {
            return true;
          }, &error);
    };
    require(release_generation(teardown_held) && release_generation(teardown_idle),
            "both generations receive durable released tombstones before teardown");
    auto teardown_lock_blocker = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        teardown_held, teardown_directory.wstring(), &error);
    require(teardown_lock_blocker != nullptr &&
                !chast::host::detail::remove_released_portable_helper_input_journals_for_test(
                    scope.instance_id, teardown_directory.wstring(), &error),
            "instance teardown defers lock removal while a journal store handle remains open");
    teardown_lock_blocker.reset();
    require(chast::host::detail::remove_released_portable_helper_input_journals_for_test(
                scope.instance_id, teardown_directory.wstring(), &error),
            "instance teardown retries and removes only verified released journal artifacts");
    WIN32_FIND_DATAW remaining_artifact{};
    const std::wstring teardown_pattern =
        (teardown_directory / L"input-*").wstring();
    HANDLE remaining = FindFirstFileW(teardown_pattern.c_str(), &remaining_artifact);
    const bool no_journal_artifacts = remaining == INVALID_HANDLE_VALUE &&
        GetLastError() == ERROR_FILE_NOT_FOUND;
    if (remaining != INVALID_HANDLE_VALUE) FindClose(remaining);
    require(no_journal_artifacts,
            "released journal data, temporary files, and locks are removed together");

    const std::wstring malformed_artifact =
        (teardown_directory /
         L"input-51000000000000000000000000000000-invalid.bad").wstring();
    HANDLE invalid_file = CreateFileW(malformed_artifact.c_str(), GENERIC_WRITE,
        0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool invalid_created = invalid_file != INVALID_HANDLE_VALUE;
    if (invalid_created) CloseHandle(invalid_file);
    require(invalid_created &&
                !chast::host::detail::remove_released_portable_helper_input_journals_for_test(
                    scope.instance_id, teardown_directory.wstring(), &error),
            "instance teardown rejects unknown journal-shaped artifacts");
}

int portable_helper_cleanup_journal_child(int argc, char** argv) {
    using namespace chast::host;
    if (argc != 10) return 2;
    const std::string mode(argv[2]);
    if (mode != "pause" && mode != "complete" && mode != "replay") return 3;

    std::vector<uint8_t> directory_bytes, instance_bytes, connection_bytes;
    if (!chast::hex_decode(argv[3], directory_bytes) ||
        directory_bytes.empty())
      return 4;
    const std::string directory_utf8(directory_bytes.begin(),
                                     directory_bytes.end());
    const std::filesystem::path directory(widen(directory_utf8));
    if (directory.empty()) return 4;
    if (!chast::hex_decode(argv[4], instance_bytes) ||
        instance_bytes.size() != kPortableHelperInstanceIdBytes ||
        !chast::hex_decode(argv[5], connection_bytes) ||
        connection_bytes.size() != kPortableHelperInstanceIdBytes)
      return 5;
    PortableHelperInputJournalScope scope;
    std::copy(instance_bytes.begin(), instance_bytes.end(), scope.instance_id.begin());
    std::copy(connection_bytes.begin(), connection_bytes.end(), scope.connection_id.begin());
    try {
      scope.windows_session_id = static_cast<uint32_t>(std::stoul(argv[6]));
      scope.generation = std::stoull(argv[7]);
    } catch (...) {
      return 6;
    }
    if (scope.windows_session_id == 0 || scope.generation == 0) return 7;

    const std::wstring reached_name(argv[8], argv[8] + strlen(argv[8]));
    const std::wstring resume_name(argv[9], argv[9] + strlen(argv[9]));
    HANDLE reached = OpenEventW(EVENT_MODIFY_STATE, FALSE, reached_name.c_str());
    HANDLE resume = OpenEventW(SYNCHRONIZE, FALSE, resume_name.c_str());
    if (reached == nullptr || resume == nullptr) {
      if (reached != nullptr) CloseHandle(reached);
      if (resume != nullptr) CloseHandle(resume);
      return 8;
    }

    std::string error;
    auto store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        scope, directory.wstring(), &error);
    if (!store) {
      CloseHandle(reached);
      CloseHandle(resume);
      return 9;
    }
    const std::wstring marker_path =
        (directory / L"cleanup-effects.bin").wstring();
    const auto executor = [&](const PortableHelperInputJournalScope& actual_scope,
                              const PortableHelperInputJournalImage& image,
                              std::string* executor_error) {
      if (actual_scope.instance_id != scope.instance_id ||
          actual_scope.connection_id != scope.connection_id ||
          actual_scope.windows_session_id != scope.windows_session_id ||
          actual_scope.generation != scope.generation || image.released ||
          image.possible.keys.size() != 1) {
        if (executor_error != nullptr)
          *executor_error = "cleanup child received unexpected journal state";
        return false;
      }
      HANDLE marker = CreateFileW(marker_path.c_str(), FILE_APPEND_DATA,
          FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
      if (marker == INVALID_HANDLE_VALUE) {
        if (executor_error != nullptr)
          *executor_error = "cleanup child cannot open effect counter";
        return false;
      }
      const uint8_t effect = 0xA5;
      DWORD written = 0;
      const bool recorded = WriteFile(marker, &effect, sizeof(effect),
                                      &written, nullptr) != FALSE &&
          written == sizeof(effect) && FlushFileBuffers(marker) != FALSE;
      CloseHandle(marker);
      if (!recorded) {
        if (executor_error != nullptr)
          *executor_error = "cleanup child cannot durably record its simulated effect";
        return false;
      }
      if (mode == "pause") {
        if (!SetEvent(reached)) return false;
        return WaitForSingleObject(resume, INFINITE) == WAIT_OBJECT_0;
      }
      return true;
    };

    const bool recovered = recover_portable_helper_input_journal(
        scope, *store, executor, &error);
    store.reset();
    CloseHandle(reached);
    CloseHandle(resume);
    return recovered ? 0 : 9;
}

int portable_helper_cleanup_pipe_child(int argc, char** argv) {
    using namespace chast::host;
    if (argc != 12 ||
        std::string(argv[1]) != "--portable-helper-cleanup-pipe-child")
      return 2;
    const std::string mode(argv[2]);
    if (mode != "ack-loss" && mode != "replay" &&
        mode != "crash-before-tombstone" && mode != "retry")
      return 3;

    std::vector<uint8_t> directory_bytes, instance_bytes, connection_bytes;
    if (!chast::hex_decode(argv[3], directory_bytes) || directory_bytes.empty() ||
        !chast::hex_decode(argv[4], instance_bytes) ||
        instance_bytes.size() != kPortableHelperInstanceIdBytes ||
        !chast::hex_decode(argv[5], connection_bytes) ||
        connection_bytes.size() != kPortableHelperInstanceIdBytes)
      return 4;
    const std::string directory_utf8(directory_bytes.begin(),
                                     directory_bytes.end());
    const std::filesystem::path directory(widen(directory_utf8));
    PortableHelperInputJournalScope scope;
    std::copy(instance_bytes.begin(), instance_bytes.end(),
              scope.instance_id.begin());
    std::copy(connection_bytes.begin(), connection_bytes.end(),
              scope.connection_id.begin());
    uint64_t session = 0, generation = 0, broker_pid = 0, broker_created = 0;
    try {
      session = std::stoull(argv[6]);
      generation = std::stoull(argv[7]);
      broker_pid = std::stoull(argv[8]);
      broker_created = std::stoull(argv[9]);
    } catch (...) {
      return 5;
    }
    if (directory.empty() || session == 0 || session > 0xffffffffull ||
        generation == 0 || broker_pid == 0 || broker_pid > 0xffffffffull ||
        broker_created == 0)
      return 6;
    scope.windows_session_id = static_cast<uint32_t>(session);
    scope.generation = generation;

    PortableHelperProcessIdentity server_identity;
    std::string error;
    if (!query_portable_helper_process_identity(
            static_cast<uint32_t>(broker_pid), &server_identity, &error) ||
        server_identity.creation_time != broker_created)
      return 7;
    auto channel = PortableHelperPipe::ConnectInputCleanupClient(
        scope.instance_id, scope.connection_id, scope.generation,
        server_identity, 10000, &error);
    if (!channel) return 8;
    PortableHelperProcessIdentity peer_identity;
    if (!channel->AuthenticatedPeer(&peer_identity, &error) ||
        peer_identity.process_id != server_identity.process_id ||
        peer_identity.creation_time != server_identity.creation_time)
      return 9;

    const std::wstring reached_name(argv[10], argv[10] + strlen(argv[10]));
    const std::wstring resume_name(argv[11], argv[11] + strlen(argv[11]));
    HANDLE reached = OpenEventW(EVENT_MODIFY_STATE, FALSE, reached_name.c_str());
    HANDLE resume = OpenEventW(SYNCHRONIZE, FALSE, resume_name.c_str());
    if (reached == nullptr || resume == nullptr) {
      if (reached != nullptr) CloseHandle(reached);
      if (resume != nullptr) CloseHandle(resume);
      return 10;
    }

    const auto recover = [&](std::string* recovery_error) {
      auto store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
          scope, directory.wstring(), recovery_error);
      if (!store) return false;
      const std::wstring marker_path =
          (directory / L"cleanup-pipe-effects.bin").wstring();
      const auto executor = [&](const PortableHelperInputJournalScope& actual_scope,
                                const PortableHelperInputJournalImage& image,
                                std::string* executor_error) {
        if (mode == "replay" ||
            actual_scope.instance_id != scope.instance_id ||
            actual_scope.connection_id != scope.connection_id ||
            actual_scope.windows_session_id != scope.windows_session_id ||
            actual_scope.generation != scope.generation || image.released ||
            image.possible.keys.size() != 1) {
          if (executor_error != nullptr)
            *executor_error = "cleanup pipe replay unexpectedly executed an effect";
          return false;
        }
        HANDLE marker = CreateFileW(
            marker_path.c_str(), FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (marker == INVALID_HANDLE_VALUE) {
          if (executor_error != nullptr)
            *executor_error = "cleanup pipe child cannot open its effect marker";
          return false;
        }
        const uint8_t effect = 0xA5;
        DWORD written = 0;
        const bool recorded = WriteFile(marker, &effect, sizeof(effect),
                                        &written, nullptr) != FALSE &&
            written == sizeof(effect) && FlushFileBuffers(marker) != FALSE;
        CloseHandle(marker);
        if (!recorded && executor_error != nullptr)
          *executor_error = "cleanup pipe child cannot persist its effect marker";
        if (!recorded) return false;
        if (mode == "crash-before-tombstone" &&
            (!SetEvent(reached) ||
             WaitForSingleObject(resume, 30000) != WAIT_OBJECT_0)) {
          if (executor_error != nullptr)
            *executor_error = "cleanup pipe child was not released from its effect barrier";
          return false;
        }
        return true;
      };
      const bool recovered = recover_portable_helper_input_journal(
          scope, *store, executor, recovery_error);
      store.reset();
      if (mode == "ack-loss" && recovered) {
        if (!SetEvent(reached) ||
            WaitForSingleObject(resume, 10000) != WAIT_OBJECT_0) {
          if (recovery_error != nullptr)
            *recovery_error = "cleanup pipe child was not released from its ACK barrier";
          return false;
        }
      }
      return recovered;
    };

    const bool completed = chast::host::detail::run_portable_helper_input_cleanup_worker_transaction(
        *channel, scope, recover, &error);
    channel.reset();
    CloseHandle(reached);
    CloseHandle(resume);
    return completed ? 0 : 11;
}

void portable_helper_cleanup_worker_crash_recovery() {
    using namespace chast::host;
    if (!process_can_harden_machine_state()) {
      std::printf("skip cleanup child crash recovery (elevated admin or SYSTEM token required)\n");
      return;
    }

    const auto directory = std::filesystem::temp_directory_path() /
        (L"chast-cleanup-崩溃恢复-" +
         std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(GetTickCount64()));
    struct DirectoryCleanup final {
      std::filesystem::path path;
      ~DirectoryCleanup() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
      }
    } cleanup{directory};
    require(CreateDirectoryW(directory.c_str(), nullptr) != FALSE &&
                chast::harden_machine_state_directory(directory.wstring(), nullptr),
            "create a protected directory for cleanup child crash recovery");

    PortableHelperInputJournalScope scope;
    scope.windows_session_id = 9;
    scope.generation = 73;
    require(secure_random(scope.instance_id.data(), scope.instance_id.size()) &&
                secure_random(scope.connection_id.data(), scope.connection_id.size()),
            "create an isolated journal scope for cleanup child crash recovery");
    std::string error;
    auto store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        scope, directory.wstring(), &error);
    require(store != nullptr, "open the isolated cleanup crash journal");
    if (!store) return;
    auto journal = std::make_unique<PortableHelperInputJournal>(scope,
        [&store](const PortableHelperInputJournalImage& image,
                 std::string* persist_error) {
          return store->Persist(image, persist_error);
        });
    require(journal->Initialize(&error), "initialize the cleanup crash journal");
    chast::InputSideEffectIntent down;
    down.sequence = 1;
    down.api = chast::InputSideEffectApi::SendInput;
    down.input_desktop_name = "Default";
    INPUT key{};
    key.type = INPUT_KEYBOARD;
    key.ki.wVk = 'K';
    key.ki.dwExtraInfo = chast::kInputInjectionTag;
    down.inputs.push_back(key);
    require(journal->Prepare(down, &error) &&
                journal->Complete(chast::InputSideEffectResult{
                    1, chast::InputSideEffectApi::SendInput, 1,
                    ERROR_SUCCESS, true}, &error),
            "persist a possible held key before terminating a cleanup child");
    journal.reset();
    store.reset();

    std::array<uint8_t, 16> event_nonce{};
    require(secure_random(event_nonce.data(), event_nonce.size()),
            "generate private synchronization names for cleanup child processes");
    const std::string event_suffix = hex_encode(event_nonce.data(), event_nonce.size());
    const std::wstring reached_name = widen("Local\\ChastCleanupReached-" + event_suffix);
    const std::wstring resume_name = widen("Local\\ChastCleanupResume-" + event_suffix);
    HANDLE reached = CreateEventW(nullptr, TRUE, FALSE, reached_name.c_str());
    HANDLE resume = CreateEventW(nullptr, TRUE, FALSE, resume_name.c_str());
    struct EventCleanup final {
      HANDLE reached;
      HANDLE resume;
      ~EventCleanup() {
        if (reached != nullptr) CloseHandle(reached);
        if (resume != nullptr) CloseHandle(resume);
      }
    } event_cleanup{reached, resume};
    require(reached != nullptr && resume != nullptr,
            "create private synchronization events for cleanup child processes");
    if (reached == nullptr || resume == nullptr) return;

    const auto marker_path = directory / L"cleanup-effects.bin";
    const auto run_child = [&](const char* mode, bool terminate_after_effect) {
      const std::wstring executable = executable_path();
      const std::string directory_utf8 = narrow(directory.wstring());
      const std::string encoded_directory = hex_encode(
          reinterpret_cast<const uint8_t*>(directory_utf8.data()),
          directory_utf8.size());
      const auto quote = [](const std::wstring& value) {
        return L"\"" + value + L"\"";
      };
      const std::wstring command = quote(executable) +
          L" --portable-helper-cleanup-journal-child " + widen(mode) + L" " +
          widen(encoded_directory) + L" " +
          widen(hex_encode(scope.instance_id.data(), scope.instance_id.size())) + L" " +
          widen(hex_encode(scope.connection_id.data(), scope.connection_id.size())) + L" " +
          std::to_wstring(scope.windows_session_id) + L" " +
          std::to_wstring(scope.generation) + L" " + quote(reached_name) + L" " +
          quote(resume_name);
      std::vector<wchar_t> command_line(command.begin(), command.end());
      command_line.push_back(L'\0');
      STARTUPINFOW startup{sizeof(startup)};
      PROCESS_INFORMATION child{};
      if (!CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                          nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                          &startup, &child))
        return false;
      CloseHandle(child.hThread);
      if (terminate_after_effect) {
        const bool reached_effect =
            WaitForSingleObject(reached, 10000) == WAIT_OBJECT_0;
        const bool terminated =
            TerminateProcess(child.hProcess, ERROR_CANCELLED) != FALSE;
        const bool exited = WaitForSingleObject(child.hProcess, 10000) == WAIT_OBJECT_0;
        DWORD exit_code = 0;
        const bool queried = exited && GetExitCodeProcess(child.hProcess, &exit_code);
        CloseHandle(child.hProcess);
        return reached_effect && terminated && queried &&
            exit_code == ERROR_CANCELLED;
      }
      const DWORD waited = WaitForSingleObject(child.hProcess, 10000);
      DWORD exit_code = ERROR_GEN_FAILURE;
      const bool succeeded = waited == WAIT_OBJECT_0 &&
          GetExitCodeProcess(child.hProcess, &exit_code) != FALSE &&
          exit_code == ERROR_SUCCESS;
      if (waited != WAIT_OBJECT_0) {
        (void)TerminateProcess(child.hProcess, ERROR_TIMEOUT);
        (void)WaitForSingleObject(child.hProcess, 5000);
      }
      CloseHandle(child.hProcess);
      return succeeded;
    };

    require(run_child("pause", true),
            "terminate the cleanup child after its simulated release but before tombstone commit");
    store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        scope, directory.wstring(), &error);
    PortableHelperInputJournalImage loaded;
    bool found = false;
    require(store != nullptr && store->Load(&loaded, &found, &error) && found &&
                !loaded.released && loaded.possible.keys.size() == 1,
            "child termination leaves the durable possible input state retryable");
    store.reset();

    require(run_child("complete", false),
            "restart cleanup in a child process and durably commit the released tombstone");
    store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        scope, directory.wstring(), &error);
    require(store != nullptr && store->Load(&loaded, &found, &error) && found &&
                loaded.released && loaded.possible.keys.empty(),
            "restarted child leaves a durable empty tombstone");
    store.reset();

    require(run_child("replay", false),
            "simulate losing the cleanup result and retry from a separate process");
    std::error_code size_error;
    const uintmax_t cleanup_effect_count =
        std::filesystem::file_size(marker_path, size_error);
    require(!size_error && cleanup_effect_count == 2,
            "restart retries an interrupted effect once and skips a durable tombstone after ACK loss");
}

void portable_helper_cleanup_worker_pipe_ack_loss() {
    using namespace chast::host;
    if (!process_can_harden_machine_state()) {
      std::printf("skip cleanup pipe ACK-loss regression (elevated admin or SYSTEM token required)\n");
      return;
    }
    PortableHelperProcessIdentity broker;
    std::string error;
    require(current_portable_helper_process_identity(&broker, &error) &&
                broker.session_id != 0,
            "cleanup pipe test captures its interactive broker identity");

    const auto directory = std::filesystem::temp_directory_path() /
        (L"chast-cleanup-pipe-ACK-" +
         std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(GetTickCount64()));
    struct DirectoryCleanup final {
      std::filesystem::path path;
      ~DirectoryCleanup() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
      }
    } directory_cleanup{directory};
    require(CreateDirectoryW(directory.c_str(), nullptr) != FALSE &&
                chast::harden_machine_state_directory(directory.wstring(), nullptr),
            "create a protected isolated journal directory for pipe ACK-loss testing");

    PortableHelperInputJournalScope scope;
    scope.windows_session_id = broker.session_id;
    scope.generation = 0x73;
    require(secure_random(scope.instance_id.data(), scope.instance_id.size()) &&
                secure_random(scope.connection_id.data(), scope.connection_id.size()),
            "create a unique instance and connection scope for cleanup pipe testing");
    const auto initialize_held_journal = [&] {
      auto backing = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
          scope, directory.wstring(), &error);
      if (!backing) return false;
      auto journal = std::make_unique<PortableHelperInputJournal>(scope,
          [&backing](const PortableHelperInputJournalImage& image,
                     std::string* persist_error) {
            return backing->Persist(image, persist_error);
          });
      chast::InputSideEffectIntent down;
      down.sequence = 1;
      down.api = chast::InputSideEffectApi::SendInput;
      down.input_desktop_name = "Default";
      INPUT key{};
      key.type = INPUT_KEYBOARD;
      key.ki.wVk = 'P';
      key.ki.dwExtraInfo = chast::kInputInjectionTag;
      down.inputs.push_back(key);
      return journal->Initialize(&error) && journal->Prepare(down, &error) &&
          journal->Complete(chast::InputSideEffectResult{
              1, chast::InputSideEffectApi::SendInput, 1,
              ERROR_SUCCESS, true}, &error);
    };
    require(initialize_held_journal(),
            "persist a possible key state before testing authenticated cleanup IPC");

    std::array<uint8_t, 16> nonce{};
    require(secure_random(nonce.data(), nonce.size()),
            "create private event names for cleanup pipe synchronization");
    const std::string suffix = hex_encode(nonce.data(), nonce.size());
    const std::wstring reached_name =
        widen("Local\\ChastCleanupPipeReached-" + suffix);
    const std::wstring resume_name =
        widen("Local\\ChastCleanupPipeResume-" + suffix);
    HANDLE reached = CreateEventW(nullptr, TRUE, FALSE, reached_name.c_str());
    HANDLE resume = CreateEventW(nullptr, TRUE, FALSE, resume_name.c_str());
    struct EventCleanup final {
      HANDLE reached;
      HANDLE resume;
      ~EventCleanup() {
        if (reached != nullptr) CloseHandle(reached);
        if (resume != nullptr) CloseHandle(resume);
      }
    } event_cleanup{reached, resume};
    require(reached != nullptr && resume != nullptr,
            "create private synchronization events for cleanup pipe children");
    if (reached == nullptr || resume == nullptr) return;

    struct ChildProcess final {
      HANDLE process = nullptr;
      DWORD process_id = 0;
      ~ChildProcess() { reset(); }
      void reset() {
        if (process == nullptr) return;
        if (WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
          (void)TerminateProcess(process, ERROR_CANCELLED);
          (void)WaitForSingleObject(process, 5000);
        }
        CloseHandle(process);
        process = nullptr;
        process_id = 0;
      }
    } child;

    const std::string directory_utf8 = narrow(directory.wstring());
    const std::string encoded_directory = hex_encode(
        reinterpret_cast<const uint8_t*>(directory_utf8.data()),
        directory_utf8.size());
    const auto quote = [](const std::wstring& value) {
      return L"\"" + value + L"\"";
    };
    const auto launch_child = [&](const char* mode) {
      const std::wstring executable = executable_path();
      const std::wstring command = quote(executable) +
          L" --portable-helper-cleanup-pipe-child " + widen(mode) + L" " +
          widen(encoded_directory) + L" " +
          widen(hex_encode(scope.instance_id.data(), scope.instance_id.size())) + L" " +
          widen(hex_encode(scope.connection_id.data(), scope.connection_id.size())) + L" " +
          std::to_wstring(scope.windows_session_id) + L" " +
          std::to_wstring(scope.generation) + L" " +
          std::to_wstring(broker.process_id) + L" " +
          std::to_wstring(broker.creation_time) + L" " + quote(reached_name) + L" " +
          quote(resume_name);
      std::vector<wchar_t> command_line(command.begin(), command.end());
      command_line.push_back(L'\0');
      STARTUPINFOW startup{sizeof(startup)};
      PROCESS_INFORMATION created{};
      if (!CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                          nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                          &startup, &created))
        return false;
      CloseHandle(created.hThread);
      child.process = created.hProcess;
      child.process_id = created.dwProcessId;
      return true;
    };
    const auto start_transaction = [&](const char* mode,
        std::unique_ptr<PortableHelperPipe>* endpoint) {
      *endpoint = PortableHelperPipe::CreateInputCleanupServer(
          scope.instance_id, scope.connection_id, scope.generation,
          broker.logon_sid, &error);
      if (!*endpoint || !launch_child(mode)) return false;
      PortableHelperProcessIdentity child_identity;
      if (!query_portable_helper_process_identity(
              child.process_id, &child_identity, &error) ||
          !(*endpoint)->Accept(child_identity, 10000, &error))
        return false;
      PortableHelperMessage request;
      return make_portable_helper_input_cleanup_request(
                 scope, scope.generation, &request, &error) &&
          (*endpoint)->Send(std::move(request), 5000, &error);
    };

    const auto marker_path = directory / L"cleanup-pipe-effects.bin";
    std::unique_ptr<PortableHelperPipe> endpoint;
    require(start_transaction("crash-before-tombstone", &endpoint),
            "authenticate cleanup child and send its exact scoped release request");
    require(WaitForSingleObject(reached, 10000) == WAIT_OBJECT_0,
            "cleanup child records its effect and pauses before tombstone commit");
    endpoint.reset();
    require(TerminateProcess(child.process, ERROR_CANCELLED) != FALSE &&
                WaitForSingleObject(child.process, 10000) == WAIT_OBJECT_0,
            "kill the isolated cleanup child after effect but before durable release");
    DWORD killed_exit = ERROR_SUCCESS;
    require(GetExitCodeProcess(child.process, &killed_exit) != FALSE &&
                killed_exit == ERROR_CANCELLED,
            "forced cleanup-child exit is confirmed at the pre-tombstone boundary");
    child.reset();

    auto store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        scope, directory.wstring(), &error);
    PortableHelperInputJournalImage loaded;
    bool found = false;
    require(store != nullptr && store->Load(&loaded, &found, &error) && found &&
                !loaded.released && loaded.possible.keys.size() == 1,
            "child death before tombstone leaves the durable possible state retryable");
    store.reset();

    require(start_transaction("retry", &endpoint),
            "restart cleanup in a separate authenticated child after pre-commit crash");
    PortableHelperMessage acknowledgement;
    require(endpoint->Receive(&acknowledgement, 10000, &error) &&
                acknowledgement.type == PortableHelperMessageType::Acknowledgement &&
                acknowledgement.request_id == scope.generation &&
                acknowledgement.payload == std::vector<uint8_t>{1},
            "crash recovery retries the pending release and returns a scoped ACK");
    require(WaitForSingleObject(child.process, 10000) == WAIT_OBJECT_0,
            "restarted cleanup child exits after committing the released tombstone");
    DWORD retry_exit = ERROR_GEN_FAILURE;
    require(GetExitCodeProcess(child.process, &retry_exit) != FALSE &&
                retry_exit == ERROR_SUCCESS,
            "restarted cleanup child confirms durable recovery success");
    endpoint.reset();
    child.reset();
    store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        scope, directory.wstring(), &error);
    require(store != nullptr && store->Load(&loaded, &found, &error) && found &&
                loaded.released && loaded.possible.keys.empty(),
            "recovery retry durably closes the original crashed generation");
    store.reset();

    std::error_code size_error;
    uintmax_t effect_count = std::filesystem::file_size(marker_path, size_error);
    require(!size_error && effect_count == 2,
            "pre-tombstone crash is retried conservatively after one uncertain effect");

    scope.generation = 0x74;
    require(ResetEvent(reached) != FALSE && ResetEvent(resume) != FALSE &&
                initialize_held_journal(),
            "seed a second generation for the post-tombstone ACK-loss scenario");
    require(start_transaction("ack-loss", &endpoint),
            "authenticate a cleanup child for the post-commit ACK-loss scenario");
    require(WaitForSingleObject(reached, 10000) == WAIT_OBJECT_0,
            "cleanup child durably releases the second generation before its ACK barrier");
    endpoint.reset();
    require(SetEvent(resume) != FALSE,
            "release cleanup child after deliberately closing its ACK pipe");
    require(WaitForSingleObject(child.process, 10000) == WAIT_OBJECT_0,
            "cleanup child exits after its durable response loses the pipe");
    DWORD first_exit = ERROR_SUCCESS;
    require(GetExitCodeProcess(child.process, &first_exit) != FALSE &&
                first_exit == 11,
            "worker transaction reports failure when the post-commit ACK is lost");
    child.reset();

    store = chast::host::detail::open_portable_helper_input_journal_file_store_for_test(
        scope, directory.wstring(), &error);
    require(store != nullptr && store->Load(&loaded, &found, &error) && found &&
                loaded.released && loaded.possible.keys.empty(),
            "lost ACK leaves a durable released tombstone available to retry");
    store.reset();

    require(start_transaction("replay", &endpoint),
            "restart a separate authenticated cleanup child for idempotent retry");
    acknowledgement = {};
    require(endpoint->Receive(&acknowledgement, 10000, &error) &&
                acknowledgement.type == PortableHelperMessageType::Acknowledgement &&
                acknowledgement.request_id == scope.generation &&
                acknowledgement.payload == std::vector<uint8_t>{1},
            "retry receives success only after reading the durable released tombstone");
    require(WaitForSingleObject(child.process, 10000) == WAIT_OBJECT_0,
            "replayed cleanup child exits after acknowledging its no-op recovery");
    DWORD replay_exit = ERROR_GEN_FAILURE;
    require(GetExitCodeProcess(child.process, &replay_exit) != FALSE &&
                replay_exit == ERROR_SUCCESS,
            "replayed cleanup child reports successful idempotent completion");
    endpoint.reset();
    child.reset();

    effect_count = std::filesystem::file_size(marker_path, size_error);
    require(!size_error && effect_count == 3,
            "durable tombstone prevents the ACK-loss retry from repeating cleanup effects");
}

void portable_helper_authorization() {
    using namespace chast::host;
    PortableHelperInstanceId instance{};
    PortableHelperConnectionId connection{};
    instance[0] = 0x31;
    connection[0] = 0x72;
    constexpr uint32_t windows_session = 8;
    constexpr uint32_t operations =
        static_cast<uint32_t>(PortableHelperOperation::CaptureFrames) |
        static_cast<uint32_t>(PortableHelperOperation::SendKeyboardInput);
    std::string error;

    PortableHelperLocalApprovalGate approval_gate;
    PortableHelperPendingApproval pending_approval;
    PortableHelperLocalApprovalReceipt approval_receipt;
    require(!approval_gate.QueueRemoteRequest(
                instance, connection, 0, operations, &pending_approval, nullptr),
            "remote helper request cannot queue a Session 0 approval");
    require(!approval_gate.QueueRemoteRequest(
                instance, connection, windows_session, operations | (1u << 7),
                &pending_approval, nullptr),
            "remote helper request cannot queue unknown capabilities");
    require(approval_gate.QueueRemoteRequest(
                instance, connection, windows_session, operations,
                &pending_approval, &error) &&
                pending_approval.view().requested_operations == operations &&
                approval_gate.pending_count() == 1,
            "remote request only creates an opaque pending local-approval item");
    bool wrong_thread_approval_succeeded = false;
    std::thread non_ui_approval([&] {
        std::string thread_error;
        wrong_thread_approval_succeeded = approval_gate.Approve(
            std::move(pending_approval), operations,
            [](const PortableHelperApprovalRequestView&, uint32_t,
               std::string*) { return true; },
            &approval_receipt, &thread_error);
    });
    non_ui_approval.join();
    require(!wrong_thread_approval_succeeded && pending_approval &&
                approval_gate.pending_count() == 1,
            "remote/network worker threads cannot approve a queued helper request");
    PortableHelperPendingApproval duplicate_pending;
    require(!approval_gate.QueueRemoteRequest(
                instance, connection, windows_session, operations,
                &duplicate_pending, &error),
            "one connection cannot flood the local approval queue");
    require(approval_gate.Approve(
                std::move(pending_approval),
                static_cast<uint32_t>(PortableHelperOperation::CaptureFrames),
                [connection](
                    const PortableHelperApprovalRequestView& request,
                    uint32_t approved_operations, std::string*) {
                  return request.connection_id == connection &&
                      request.windows_session_id == 8 &&
                      approved_operations == static_cast<uint32_t>(
                          PortableHelperOperation::CaptureFrames);
                },
                &approval_receipt, &error) &&
                approval_receipt && approval_gate.pending_count() == 0,
            "local approval revalidates scope and can reduce requested capabilities");
    PortableHelperAuthorization reduced_authorization;
    PortableHelperGrant reduced_grant;
    require(reduced_authorization.BeginGrant(std::move(approval_receipt),
                                             &reduced_grant, &error) &&
                reduced_grant.operations == static_cast<uint32_t>(
                    PortableHelperOperation::CaptureFrames),
            "one-use approval receipt mints only the locally approved capability mask");
    require(!reduced_authorization.BeginGrant(std::move(approval_receipt),
                                              &reduced_grant, &error),
            "a consumed local approval receipt cannot mint a second grant");

    PortableHelperConnectionId stale_connection = connection;
    stale_connection[2] = 0x21;
    PortableHelperPendingApproval stale_approval;
    require(approval_gate.QueueRemoteRequest(
                instance, stale_connection, windows_session, operations,
                &stale_approval, &error),
            "queue a second approval request for stale-state coverage");
    PortableHelperLocalApprovalReceipt stale_receipt;
    require(!approval_gate.Approve(
                std::move(stale_approval), operations,
                [](const PortableHelperApprovalRequestView&, uint32_t,
                   std::string* error) {
                  if (error != nullptr) *error = "connection is no longer active";
                  return false;
                },
                &stale_receipt, &error) &&
                !stale_receipt && approval_gate.pending_count() == 0,
            "changed connection state consumes the pending request without issuing a receipt");

    PortableHelperConnectionId denied_connection = connection;
    denied_connection[3] = 0x47;
    PortableHelperPendingApproval denied_approval;
    require(approval_gate.QueueRemoteRequest(
                instance, denied_connection, windows_session, operations,
                &denied_approval, &error) &&
                approval_gate.Deny(std::move(denied_approval), &error) &&
                approval_gate.pending_count() == 0,
            "local denial removes the remote request without minting a capability");

    PortableHelperConnectionId disconnected_connection = connection;
    disconnected_connection[4] = 0x53;
    PortableHelperPendingApproval disconnected_approval;
    require(approval_gate.QueueRemoteRequest(
                instance, disconnected_connection, windows_session, operations,
                &disconnected_approval, &error),
            "queue a connection approval before disconnect cancellation");
    approval_gate.CancelConnection(disconnected_connection);
    PortableHelperLocalApprovalReceipt disconnected_receipt;
    require(!approval_gate.Approve(
                std::move(disconnected_approval), operations,
                [](const PortableHelperApprovalRequestView&, uint32_t,
                   std::string*) { return true; },
                &disconnected_receipt, &error) &&
                !disconnected_receipt && approval_gate.pending_count() == 0,
            "disconnect cancellation makes a queued approval unusable");

    PortableHelperAuthorization authorization;
    PortableHelperGrant grant;
    require(!begin_local_approval_test_grant(
                authorization, instance, connection, 0, operations, &grant,
                &error),
            "helper authorization rejects Session 0 grants");
    require(!begin_local_approval_test_grant(
                authorization, instance, connection, windows_session,
                operations | (1u << 7), &grant, &error),
            "helper authorization rejects unknown operation bits");
    require(begin_local_approval_test_grant(
                authorization, instance, connection, windows_session,
                operations, &grant, &error),
            "explicitly authorized helper session receives a fresh scoped grant");
    require(grant.generation == 1 && grant.operations == operations &&
                authorization.state() ==
                    PortableHelperAuthorizationState::AwaitingWorkerReady,
            "grant starts fail-closed while worker readiness is pending");
    require(!authorization.Authorize(instance, connection, windows_session,
                                     grant.generation,
                                     PortableHelperOperation::CaptureFrames),
            "desktop capabilities remain denied before WorkerReady");
    require(!begin_local_approval_test_grant(
                authorization, instance, connection, windows_session,
                operations, &grant, &error),
            "a second grant cannot replace an active pending generation");

    PortableHelperMessage start_request;
    require(make_portable_helper_session_worker_start_request(
                grant, 41, &start_request, &error),
            "serialize the locally authorized grant into a correlated service start request");
    PortableHelperGrant imported_parent_grant;
    require(parse_portable_helper_session_worker_start_request(
                start_request, instance, windows_session,
                &imported_parent_grant, &error) &&
                imported_parent_grant.connection_id == grant.connection_id &&
                imported_parent_grant.generation == grant.generation &&
                imported_parent_grant.operations == grant.operations,
            "helper service imports only the exact instance and session-scoped parent grant");
    require(!parse_portable_helper_session_worker_start_request(
                start_request, instance, windows_session + 1,
                &imported_parent_grant, &error),
            "helper service rejects a parent grant for a different Windows session");
    std::vector<uint8_t> serialized_manager_grant;
    require(encode_portable_helper_grant_payload(
                grant, &serialized_manager_grant, &error),
            "encode a scoped grant for the authenticated manager channel");
    PortableHelperGrant stale_manager_output = grant;
    require(!decode_portable_helper_grant_payload(
                serialized_manager_grant, instance, windows_session + 1,
                &stale_manager_output, &error) &&
                stale_manager_output.generation == 0 &&
                stale_manager_output.operations == 0 &&
                std::all_of(stale_manager_output.secret.begin(),
                            stale_manager_output.secret.end(),
                            [](uint8_t value) { return value == 0; }),
            "manager grant decoder rejects a wrong session and clears stale secret output");
    SecureZeroMemory(serialized_manager_grant.data(),
                     serialized_manager_grant.size());
    PortableHelperAuthorization delegated_authorization;
    require(delegated_authorization.AcceptParentAuthorizedGrant(
                grant, windows_session, &error) &&
                delegated_authorization.state() ==
                    PortableHelperAuthorizationState::AwaitingWorkerReady,
            "helper service keeps the parent-issued capability closed until its worker is ready");
    PortableHelperSecret delegated_proof{};
    require(make_portable_helper_worker_ready_proof(grant, &delegated_proof,
                                                     &error) &&
                delegated_authorization.ConfirmBrokerManagedWorkerReady(
                    grant, delegated_proof, &error) &&
                delegated_authorization.state() ==
                    PortableHelperAuthorizationState::Ready &&
                delegated_authorization.Authorize(
                    instance, connection, windows_session, grant.generation,
                    PortableHelperOperation::CaptureFrames),
            "parent accepts broker WorkerReady only with the correlated grant proof");
    SecureZeroMemory(delegated_proof.data(), delegated_proof.size());
    PortableHelperSecret forged_proof{};
    require(!delegated_authorization.ConfirmBrokerManagedWorkerReady(
                grant, forged_proof, &error),
            "parent rejects a forged or replayed broker WorkerReady proof");

    PortableHelperAuthorization worker_gate;
    require(!worker_gate.AcceptWorkerGrant(grant, windows_session + 1, &error) &&
                worker_gate.state() == PortableHelperAuthorizationState::Idle,
            "worker-side grant import rejects a different Windows session");
    require(worker_gate.AcceptWorkerGrant(grant, windows_session, &error) &&
                worker_gate.state() == PortableHelperAuthorizationState::Ready &&
                worker_gate.Authorize(instance, connection, windows_session,
                                      grant.generation,
                                      PortableHelperOperation::CaptureFrames) &&
                worker_gate.Authorize(instance, connection, windows_session,
                                      grant.generation,
                                      PortableHelperOperation::SendKeyboardInput),
            "authenticated worker stores the received grant as its local operation gate");
    require(!worker_gate.AcceptWorkerGrant(grant, windows_session, &error),
            "worker-side grant import cannot replace an active capability");

    InputEvent imported_key;
    imported_key.kind = InputKind::Key;
    imported_key.key.action = KeyAction::Down;
    imported_key.key.hid_usage = 0x04;
    PortableHelperMessage worker_input_request;
    require(make_portable_helper_input_request(
                worker_gate, grant, 99, imported_key, &worker_input_request,
                &error),
            "worker can validate a typed input request against its imported grant");
    std::promise<void> input_entered;
    auto input_entered_future = input_entered.get_future();
    std::promise<void> finish_input;
    auto finish_input_future = finish_input.get_future();
    std::vector<INPUT> applied_inputs;
    auto injector = InputInjector::create(
        true, &error,
        [&](const INPUT& input) {
          applied_inputs.push_back(input);
          if (applied_inputs.size() == 1) {
            input_entered.set_value();
            finish_input_future.wait();
          }
        },
        [] { return GetKeyboardLayout(0); });
    require(injector != nullptr,
            "worker input adapter creates its session-scoped injector");
    auto input_task = std::async(std::launch::async, [&] {
      return apply_portable_helper_worker_input_request(
          worker_gate, *injector, worker_input_request, &error);
    });
    const bool input_started = input_entered_future.wait_for(2s) ==
                               std::future_status::ready;
    const bool revocation_started =
        worker_gate.BeginRevocation([] { return true; }, &error);
    const bool lease_held = !worker_gate.WaitForOperations(10, &error);
    finish_input.set_value();
    const bool input_applied = input_task.get();
    const bool lease_drained = worker_gate.WaitForOperations(1000, &error);
    const bool revoke_finished = worker_gate.FinishRevocation(
        [&] {
          injector->release_held();
          injector->stop();
          return true;
        }, &error);
    require(input_started && revocation_started && lease_held && input_applied &&
                lease_drained && revoke_finished &&
                worker_gate.state() == PortableHelperAuthorizationState::Revoked &&
                !worker_gate.Authorize(instance, connection, windows_session,
                                       grant.generation,
                                       PortableHelperOperation::CaptureFrames) &&
                !applied_inputs.empty(),
            "worker releases input only after injection completes and capability is revoked");

    PortableHelperProcessIdentity expected_worker;
    expected_worker.process_id = 42;
    expected_worker.session_id = windows_session;
    expected_worker.creation_time = 123456;
    expected_worker.image_path = L"C:\\ProgramData\\Chast\\helper.exe";
    expected_worker.user_sid = L"S-1-5-18";
    expected_worker.logon_sid = L"S-1-5-5-0-123";
    PortableHelperProcessIdentity actual_worker = expected_worker;
    PortableHelperSecret proof{};
    require(make_portable_helper_worker_ready_proof(grant, &proof, &error),
            "worker-ready proof binds a challenge and the entire grant scope");

    class SyntheticCapturer final : public IDxgiCapturer {
     public:
      SyntheticCapturer() {
        frame_.cpu_bgra = std::make_shared<const std::vector<uint8_t>>(
            std::vector<uint8_t>{0, 0, 255, 255, 0, 255, 0, 255,
                                 255, 0, 0, 255, 255, 255, 255, 255});
        frame_.cpu_image = true;
        frame_.width = 2;
        frame_.height = 2;
        frame_.format = DXGI_FORMAT_B8G8R8A8_UNORM;
        frame_.frame_number = 7;
      }

      CaptureResult capture(std::chrono::milliseconds) override {
        return CaptureResult::Frame;
      }
      const FrameInfo& frame() const override { return frame_; }
      const CursorInfo& cursor() const override { return cursor_; }
      const DisplayInfo& display() const override { return display_; }
      AdapterDevice adapter_device() const override { return {}; }
      Error reinitialize() override { return Error::success(); }
      Error set_nv12_scale(UINT) override { return Error::success(); }
      const Error& last_error() const override { return error_; }

     private:
      FrameInfo frame_;
      CursorInfo cursor_;
      DisplayInfo display_;
      Error error_ = Error::success();
    } synthetic_capture;

    PortableHelperAuthorization capture_broker;
    PortableHelperAuthorization capture_worker_gate;
    PortableHelperGrant capture_grant;
    PortableHelperConnectionId capture_connection{};
    PortableHelperSecret capture_proof{};
    require(secure_random(capture_connection.data(), capture_connection.size()) &&
                begin_local_approval_test_grant(
                    capture_broker, instance, capture_connection,
                    windows_session,
                    static_cast<uint32_t>(PortableHelperOperation::CaptureFrames),
                    &capture_grant, &error),
            "create a scoped capture grant for a worker");
    require(make_portable_helper_worker_ready_proof(
                capture_grant, &capture_proof, &error) &&
                capture_broker.ConfirmWorkerReady(
                    capture_grant, expected_worker, actual_worker,
                    capture_proof, &error),
            "authenticate the capture grant against a worker identity");
    require(capture_worker_gate.AcceptWorkerGrant(capture_grant,
                                                   windows_session, &error),
            "worker imports the authenticated capture grant");
    PortableHelperMessage synthetic_capture_request;
    require(make_portable_helper_capture_request(
                capture_worker_gate, capture_grant, 100,
                &synthetic_capture_request, &error),
            "worker builds a fixed-scope capture request");
    PortableHelperCapturedFrame captured_frame;
    require(capture_portable_helper_worker_frame(
                capture_worker_gate, synthetic_capture,
                synthetic_capture_request, &captured_frame, &error) &&
                captured_frame.width == 2 && captured_frame.height == 2 &&
                captured_frame.frame_number == 7 &&
                captured_frame.png.size() > 8 &&
                captured_frame.png[0] == 137 && captured_frame.png[1] == 80 &&
                captured_frame.png[2] == 78 && captured_frame.png[3] == 71 &&
                captured_frame.png[4] == 13 && captured_frame.png[5] == 10 &&
                captured_frame.png[6] == 26 && captured_frame.png[7] == 10,
            "worker capture adapter encodes its leased BGRA frame as PNG");
    require(capture_worker_gate.Revoke([] { return true; }, &error) &&
                !capture_worker_gate.Authorize(
                    instance, capture_connection, windows_session,
                    capture_grant.generation,
                    PortableHelperOperation::CaptureFrames),
            "capture worker cannot start another frame after revocation");

    PortableHelperProcessIdentity wrong_worker = actual_worker;
    ++wrong_worker.process_id;
    require(!authorization.ConfirmWorkerReady(grant, expected_worker,
                                               wrong_worker, proof, &error),
            "WorkerReady rejects a different SCM worker process");
    PortableHelperProcessIdentity wrong_session_worker = expected_worker;
    ++wrong_session_worker.session_id;
    require(!authorization.ConfirmWorkerReady(grant, wrong_session_worker,
                                               wrong_session_worker, proof,
                                               &error),
            "WorkerReady rejects an otherwise valid worker in another Windows session");
    PortableHelperSecret invalid_proof = proof;
    invalid_proof[0] ^= 0x80;
    require(!authorization.ConfirmWorkerReady(grant, expected_worker,
                                               actual_worker, invalid_proof,
                                               &error),
            "WorkerReady rejects a forged challenge proof");
    require(authorization.ConfirmWorkerReady(grant, expected_worker,
                                              actual_worker, proof, &error),
            "WorkerReady opens the capability gate only after identity and proof checks");
    require(authorization.Authorize(instance, connection, windows_session,
                                    grant.generation,
                                    PortableHelperOperation::CaptureFrames) &&
                authorization.Authorize(instance, connection, windows_session,
                                        grant.generation,
                                        PortableHelperOperation::SendKeyboardInput),
            "only operations included in the ready grant are authorized");
    require(!authorization.Authorize(instance, connection, windows_session,
                                     grant.generation,
                                     PortableHelperOperation::SendPointerInput) &&
                !authorization.Authorize(instance, connection, windows_session + 1,
                                         grant.generation,
                                         PortableHelperOperation::CaptureFrames),
            "ungranted operations and other Windows sessions are denied");

    PortableHelperMessage capture_request;
    require(make_portable_helper_capture_request(authorization, grant, 100,
                                                  &capture_request, &error) &&
                capture_request.type ==
                    PortableHelperMessageType::CaptureFrameRequest &&
                capture_request.payload.size() == 28,
            "capture uses a fixed scoped request instead of an arbitrary command");
    {
        PortableHelperAuthorization::OperationLease capture_lease;
        PortableHelperOperation operation{};
        require(acquire_portable_helper_desktop_request(
                    authorization, capture_request, &capture_lease, &operation,
                    nullptr, &error) &&
                    operation == PortableHelperOperation::CaptureFrames &&
                    static_cast<bool>(capture_lease),
                "capture request acquires a capability lease before side effects");
    }

    InputEvent requested_key;
    requested_key.kind = InputKind::Key;
    requested_key.key.action = KeyAction::Down;
    requested_key.key.hid_usage = 0x04;
    PortableHelperMessage input_request;
    require(make_portable_helper_input_request(authorization, grant, 101,
                                                requested_key, &input_request,
                                                &error) &&
                input_request.type ==
                    PortableHelperMessageType::InputEventRequest &&
                input_request.payload.size() == 52,
            "keyboard input uses the existing fixed InputEvent schema and scope");
    PortableHelperAuthorization::OperationLease input_lease;
    PortableHelperOperation input_operation{};
    InputEvent decoded_key;
    require(acquire_portable_helper_desktop_request(
                authorization, input_request, &input_lease, &input_operation,
                &decoded_key, &error) &&
                input_operation == PortableHelperOperation::SendKeyboardInput &&
                decoded_key.kind == InputKind::Key &&
                decoded_key.key.hid_usage == requested_key.key.hid_usage &&
                decoded_key.key.action == requested_key.key.action,
            "worker validates and leases a typed keyboard event before injection");

    InputEvent requested_pointer;
    requested_pointer.kind = InputKind::Mouse;
    requested_pointer.mouse.action = MouseAction::Move;
    requested_pointer.mouse.x = 15;
    requested_pointer.mouse.y = 27;
    require(!make_portable_helper_input_request(authorization, grant, 102,
                                                requested_pointer, &input_request,
                                                &error),
            "input encoder refuses a pointer event outside the granted operation mask");
    PortableHelperMessage wrong_session = capture_request;
    wrong_session.payload[24] ^= 1;
    PortableHelperAuthorization::OperationLease rejected_lease;
    require(!acquire_portable_helper_desktop_request(
                authorization, wrong_session, &rejected_lease, &input_operation,
                nullptr, &error) && !static_cast<bool>(rejected_lease),
            "worker rejects a desktop request bound to another Windows session");
    PortableHelperMessage stale_generation = capture_request;
    stale_generation.payload[16] ^= 1;
    require(!acquire_portable_helper_desktop_request(
                authorization, stale_generation, &rejected_lease,
                &input_operation, nullptr, &error),
            "worker rejects a desktop request from a stale connection generation");
    PortableHelperMessage wrong_connection = capture_request;
    wrong_connection.payload[0] ^= 1;
    require(!acquire_portable_helper_desktop_request(
                authorization, wrong_connection, &rejected_lease,
                &input_operation, nullptr, &error),
            "worker rejects a desktop request scoped to another connection");
    PortableHelperMessage generic_command = capture_request;
    generic_command.type = PortableHelperMessageType::Acknowledgement;
    require(!acquire_portable_helper_desktop_request(
                authorization, generic_command, &rejected_lease,
                &input_operation, nullptr, &error),
            "worker rejects generic protocol messages at the desktop operation gate");
    PortableHelperMessage malformed_input = input_request;
    malformed_input.payload.pop_back();
    require(!acquire_portable_helper_desktop_request(
                authorization, malformed_input, &rejected_lease, &input_operation,
                &decoded_key, &error),
            "worker rejects truncated typed input payloads before acquiring a lease");

    bool input_was_denied_before_release = false;
    std::promise<bool> cancellation_result;
    auto cancellation_completed = cancellation_result.get_future();
    std::promise<bool> release_result;
    auto release_completed = release_result.get_future();
    auto revoke = std::async(std::launch::async, [&] {
        return authorization.Revoke([&] {
            cancellation_result.set_value(!authorization.Authorize(
                instance, connection, windows_session, grant.generation,
                PortableHelperOperation::SendKeyboardInput));
            return true;
        }, [&] {
            input_was_denied_before_release = !authorization.Authorize(
                instance, connection, windows_session, grant.generation,
                PortableHelperOperation::SendKeyboardInput);
            release_result.set_value(input_was_denied_before_release);
            return true;
        }, &error);
    });
    require(until([&] {
                return authorization.state() ==
                    PortableHelperAuthorizationState::Revoking;
            }),
            "revocation closes the operation gate before waiting for active work");
    require(cancellation_completed.wait_for(3s) == std::future_status::ready &&
                cancellation_completed.get(),
            "revocation signals worker cancellation only after closing the gate");
    require(revoke.wait_for(30ms) == std::future_status::timeout,
            "revocation waits while an authorized input side effect holds its lease");
    require(release_completed.wait_for(0ms) == std::future_status::timeout,
            "held input is not released while an authorized operation remains in flight");
    input_lease = PortableHelperAuthorization::OperationLease{};
    require(release_completed.wait_for(3s) == std::future_status::ready &&
                release_completed.get() &&
                revoke.wait_for(3s) == std::future_status::ready && revoke.get(),
            "revocation completes only after the in-flight input lease is released");
    require(input_was_denied_before_release &&
                authorization.state() == PortableHelperAuthorizationState::Revoked &&
                !authorization.Authorize(instance, connection, windows_session,
                                         grant.generation,
                                         PortableHelperOperation::CaptureFrames),
            "revocation denies operations before input cleanup and invalidates the old generation");

    PortableHelperGrant next_grant;
    require(begin_local_approval_test_grant(
                authorization, instance, connection, windows_session,
                operations, &next_grant, &error) &&
                next_grant.generation == grant.generation + 1,
            "reconnect receives a strictly newer authorization generation");
    require(!authorization.Authorize(instance, connection, windows_session,
                                     grant.generation,
                                     PortableHelperOperation::CaptureFrames),
            "a prior connection generation cannot control a reconnected session");
    require(make_portable_helper_worker_ready_proof(next_grant, &proof, &error) &&
                authorization.ConfirmWorkerReady(next_grant, expected_worker,
                                                  actual_worker, proof, &error),
            "new generation performs a fresh worker-ready challenge");
    PortableHelperAuthorization::OperationLease pending_capture;
    require(authorization.Acquire(
                instance, connection, windows_session, next_grant.generation,
                PortableHelperOperation::CaptureFrames, &pending_capture, &error),
            "capture holds a lease while the supervisor begins bounded revocation");
    bool gate_closed_before_cancel = false;
    require(authorization.BeginRevocation([&] {
                gate_closed_before_cancel = !authorization.Authorize(
                    instance, connection, windows_session, next_grant.generation,
                    PortableHelperOperation::SendKeyboardInput);
                return true;
            }, &error) && gate_closed_before_cancel,
            "split revocation closes the gate before signaling worker cancellation");
    require(!authorization.WaitForOperations(20, &error),
            "supervisor can bound its wait for a stuck desktop operation");
    bool release_attempted_too_early = false;
    require(!authorization.FinishRevocation([&] {
                release_attempted_too_early = true;
                return true;
            }, &error) && !release_attempted_too_early &&
                authorization.state() == PortableHelperAuthorizationState::Revoking,
            "input release is refused until all operation leases have drained");
    pending_capture = PortableHelperAuthorization::OperationLease{};
    require(authorization.WaitForOperations(3000, &error),
            "operation drain completes after the worker releases its lease");
    require(!authorization.FinishRevocation([] { return false; }, &error) &&
                authorization.state() == PortableHelperAuthorizationState::Revoked &&
                !authorization.Authorize(instance, connection, windows_session,
                                         next_grant.generation,
                                         PortableHelperOperation::SendKeyboardInput),
            "failed input cleanup still revokes capability and requires channel teardown");
}

void portable_helper_approved_session() {
    using namespace chast::host;

    class FakeBackend final : public PortableHelperServiceBackend {
     public:
        bool CreateExclusive(const PortableHelperServiceSpec&, std::string*) override {
            events.push_back("create"); created = true; return true;
        }
        bool Start(const PortableHelperServiceSpec&, std::string*) override {
            events.push_back("start"); running = created; return running;
        }
        bool Connect(const PortableHelperServiceSpec& spec, uint32_t timeout_ms,
                     std::unique_ptr<PortableHelperServiceConnection>* output,
                     std::string* error) override {
            events.push_back("connect");
            if (output == nullptr || !running) {
                if (error) *error = "fake helper is not running";
                return false;
            }
            auto server = PortableHelperPipe::CreateServer(
                spec.instance_id, spec.parent.logon_sid, error);
            if (!server) return false;
            service_thread = std::thread(
                [this, server = std::move(server), spec, timeout_ms]() mutable {
                    std::string detail;
                    if (!server->Accept(spec.parent, timeout_ms, &detail)) {
                        save_error(detail);
                        return;
                    }
                    PortableHelperAuthorization worker_authorization;
                    bool worker_ready = false;
                    for (;;) {
                        PortableHelperMessage request;
                        if (!server->Receive(&request, INFINITE, &detail)) break;
                        if (request.type == PortableHelperMessageType::SessionWorkerStart) {
                            PortableHelperGrant grant;
                            PortableHelperSecret proof{};
                            if (!parse_portable_helper_session_worker_start_request(
                                    request, spec.instance_id, spec.parent.session_id,
                                    &grant, &detail) ||
                                !worker_authorization.AcceptParentAuthorizedGrant(
                                    grant, spec.parent.session_id, &detail) ||
                                !make_portable_helper_worker_ready_proof(
                                    grant, &proof, &detail) ||
                                !worker_authorization.ConfirmBrokerManagedWorkerReady(
                                    grant, proof, &detail)) {
                                SecureZeroMemory(proof.data(), proof.size());
                                break;
                            }
                            PortableHelperMessage ack;
                            ack.type = PortableHelperMessageType::Acknowledgement;
                            ack.request_id = request.request_id;
                            ack.payload = {1};
                            if (!server->Send(std::move(ack), timeout_ms, &detail)) {
                                SecureZeroMemory(proof.data(), proof.size());
                                break;
                            }
                            PortableHelperMessage ready;
                            ready.type = PortableHelperMessageType::WorkerReady;
                            ready.instance_id = grant.instance_id;
                            ready.request_id = grant.generation;
                            ready.payload.assign(proof.begin(), proof.end());
                            SecureZeroMemory(proof.data(), proof.size());
                            if (!server->Send(std::move(ready), timeout_ms, &detail)) break;
                            worker_ready = true;
                            ++starts;
                            continue;
                        }
                        if (request.type == PortableHelperMessageType::InputEventRequest) {
                            PortableHelperAuthorization::OperationLease lease;
                            PortableHelperOperation operation{};
                            InputEvent event;
                            if (!worker_ready ||
                                !acquire_portable_helper_desktop_request(
                                    worker_authorization, request, &lease,
                                    &operation, &event, &detail) ||
                                operation != PortableHelperOperation::SendKeyboardInput) {
                                detail = "fake worker rejected an unauthorized input event";
                                break;
                            }
                            PortableHelperMessage ack;
                            ack.type = PortableHelperMessageType::Acknowledgement;
                            ack.request_id = request.request_id;
                            ack.payload = {1};
                            if (!server->Send(std::move(ack), timeout_ms, &detail)) break;
                            ++inputs;
                            continue;
                        }
                        if (request.type == PortableHelperMessageType::SessionWorkerStop) {
                            if (!worker_ready || request.payload.size() != 24) {
                                detail = "fake worker rejected an invalid stop scope";
                                break;
                            }
                            if (!worker_authorization.Revoke(
                                    [] { return true; }, [] { return true; }, &detail))
                                break;
                            worker_ready = false;
                            PortableHelperMessage ack;
                            ack.type = PortableHelperMessageType::Acknowledgement;
                            ack.request_id = request.request_id;
                            ack.payload = {1};
                            if (!server->Send(std::move(ack), timeout_ms, &detail)) break;
                            ++worker_stops;
                            continue;
                        }
                        if (request.type == PortableHelperMessageType::Stop) {
                            PortableHelperMessage ack;
                            ack.type = PortableHelperMessageType::Acknowledgement;
                            ack.request_id = request.request_id;
                            ack.payload = {1};
                            if (!server->Send(std::move(ack), timeout_ms, &detail)) break;
                            ++service_stops;
                            break;
                        }
                        detail = "fake helper received an unexpected control message";
                        break;
                    }
                    if (!detail.empty()) save_error(detail);
                });
            const DWORD thread_id = GetThreadId(
                static_cast<HANDLE>(service_thread.native_handle()));
            HANDLE thread_handle = OpenThread(SYNCHRONIZE, FALSE, thread_id);
            if (thread_handle == nullptr) {
                if (error) *error = "cannot open the fake service thread handle";
                return false;
            }
            auto client = PortableHelperPipe::ConnectClient(
                spec.instance_id, spec.parent, timeout_ms, error);
            if (!client) {
                CloseHandle(thread_handle);
                return false;
            }
            auto connected = std::make_unique<PortableHelperServiceConnection>();
            connected->channel = std::move(client);
            connected->service_process = thread_handle;
            connected->service_identity = spec.parent;
            connected->instance_id = spec.instance_id;
            *output = std::move(connected);
            connected_instance = spec.instance_id;
            return true;
        }
        bool Stop(const PortableHelperServiceSpec&, std::string*) override {
            events.push_back("stop");
            running = false;
            if (service_thread.joinable()) service_thread.join();
            return true;
        }
        bool DeleteIfOwned(const PortableHelperServiceSpec&, std::string*) override {
            events.push_back("delete"); created = false; return true;
        }
        bool RemoveStagedImage(const PortableHelperServiceSpec&,
                               std::string*) override {
            events.push_back("remove-image"); return true;
        }
        ~FakeBackend() override {
            if (service_thread.joinable()) service_thread.join();
        }
        void save_error(const std::string& value) {
            std::lock_guard lock(error_mutex);
            thread_error = value;
        }

        std::vector<std::string> events;
        PortableHelperInstanceId connected_instance{};
        std::atomic<unsigned> starts{0}, inputs{0}, worker_stops{0}, service_stops{0};
        std::mutex error_mutex;
        std::string thread_error;
        bool created = false, running = false;
        std::thread service_thread;
    };

    std::string error;
    PortableHelperProcessIdentity parent;
    require(current_portable_helper_process_identity(&parent, &error) &&
                parent.session_id != 0,
            "approved-session coordinator test uses an interactive parent identity");
    PortableHelperInstanceId instance{};
    PortableHelperConnectionId connection{};
    require(secure_random(instance.data(), instance.size()) &&
                secure_random(connection.data(), connection.size()),
            "approved-session coordinator receives fresh scope identifiers");
    constexpr uint32_t operations =
        static_cast<uint32_t>(PortableHelperOperation::SendKeyboardInput);
    PortableHelperLocalApprovalGate gate;
    PortableHelperPendingApproval pending;
    PortableHelperLocalApprovalReceipt receipt;
    require(gate.QueueRemoteRequest(instance, connection, parent.session_id,
                                    operations, &pending, &error) &&
                gate.Approve(
                    std::move(pending), operations,
                    [instance, connection, session = parent.session_id](
                        const PortableHelperApprovalRequestView& request,
                        uint32_t approved, std::string*) {
                      return request.instance_id == instance &&
                          request.connection_id == connection &&
                          request.windows_session_id == session &&
                          approved == operations;
                    },
                    &receipt, &error),
            "local gate issues a one-use receipt for the approved session coordinator");

    FakeBackend backend;
    auto stage = [parent](const PortableHelperInstanceId& authorized_instance,
                          PortableHelperServiceSpec* spec,
                          std::string* stage_error) {
        std::wstring directory, image;
        return portable_helper_staging_paths(authorized_instance, &directory,
                                              &image, stage_error) &&
            make_portable_helper_service_spec(authorized_instance, image, parent,
                                              spec, stage_error);
    };
    std::unique_ptr<PortableHelperApprovedSession> session;
    require(PortableHelperApprovedSession::Start(
                std::move(receipt), backend, stage, 5000, &session, &error) &&
                session != nullptr && session->ready() &&
                session->operations() == operations &&
                backend.connected_instance == instance && backend.starts == 1,
            "the approved instance is staged and the parent gate opens only after WorkerReady");

    InputEvent key;
    key.kind = InputKind::Key;
    key.key.action = KeyAction::Down;
    key.key.hid_usage = 0x04;
    require(session->SendInputEvent(701, key, 5000, &error) &&
                backend.inputs == 1 && session->ready(),
            "ready approved session forwards an authorized typed keyboard RPC");
    InputEvent pointer;
    pointer.kind = InputKind::Mouse;
    pointer.mouse.action = MouseAction::Move;
    pointer.mouse.x = 10;
    pointer.mouse.y = 10;
    require(!session->SendInputEvent(702, pointer, 5000, &error) &&
                backend.inputs == 1 && session->ready(),
            "approved session refuses a pointer request outside its capability mask");
    require(session->Stop(5000, &error) && !session->ready() &&
                session->service_state() == PortableHelperServiceState::Removed &&
                backend.worker_stops == 1 && backend.service_stops == 1 &&
                backend.events == std::vector<std::string>(
                    {"create", "start", "connect", "stop", "delete", "remove-image"}),
            "session stop revokes the worker before cleaning the service and staged image");
    session.reset();

    PortableHelperInstanceId manager_instance{};
    PortableHelperConnectionId manager_connection{};
    require(secure_random(manager_instance.data(), manager_instance.size()) &&
                secure_random(manager_connection.data(), manager_connection.size()),
            "elevated-manager test creates an independent approved scope");
    PortableHelperLocalApprovalGate manager_gate;
    PortableHelperPendingApproval manager_pending;
    PortableHelperLocalApprovalReceipt manager_receipt;
    require(manager_gate.QueueRemoteRequest(
                manager_instance, manager_connection, parent.session_id,
                operations, &manager_pending, &error) &&
                manager_gate.Approve(
                    std::move(manager_pending), operations,
                    [](const PortableHelperApprovalRequestView&, uint32_t,
                       std::string*) { return true; },
                    &manager_receipt, &error),
            "local UI receipt is ready for transfer to the elevated manager");
    PortableHelperAuthorization original_parent_authorization;
    PortableHelperGrant manager_grant;
    require(original_parent_authorization.BeginGrant(std::move(manager_receipt),
                                                      &manager_grant, &error),
            "original host consumes its receipt before sending only the scoped grant");
    FakeBackend wrong_session_backend;
    std::unique_ptr<PortableHelperApprovedSession> wrong_session;
    const uint32_t wrong_session_id = parent.session_id == 1
        ? 2 : parent.session_id - 1;
    error.clear();
    require(!PortableHelperApprovedSession::StartAuthorizedGrant(
                manager_grant, wrong_session_id, wrong_session_backend, {},
                5000, &wrong_session, &error) && wrong_session != nullptr &&
                !wrong_session->ready() && wrong_session_backend.events.empty() &&
                error.find("different Windows session") != std::string::npos,
            "elevated manager refuses a grant for another Windows session before staging");
    wrong_session.reset();

    FakeBackend manager_backend;
    PortableHelperSecret relayed_ready_proof{};
    auto manager_stage = [parent](const PortableHelperInstanceId& authorized_instance,
                                  PortableHelperServiceSpec* spec,
                                  std::string* stage_error) {
        std::wstring directory, image;
        return portable_helper_staging_paths(authorized_instance, &directory,
                                              &image, stage_error) &&
            make_portable_helper_service_spec(authorized_instance, image, parent,
                                              spec, stage_error);
    };
    std::unique_ptr<PortableHelperApprovedSession> manager_session;
    require(PortableHelperApprovedSession::StartAuthorizedGrant(
                manager_grant, parent.session_id, manager_backend, manager_stage,
                5000, &manager_session, &error, &relayed_ready_proof) &&
                manager_session != nullptr && manager_session->ready() &&
                manager_backend.connected_instance == manager_instance &&
                original_parent_authorization.ConfirmBrokerManagedWorkerReady(
                    manager_grant, relayed_ready_proof, &error) &&
                original_parent_authorization.state() ==
                    PortableHelperAuthorizationState::Ready,
            "elevated manager starts from the parent-issued grant and returns the authenticated WorkerReady proof");
    SecureZeroMemory(relayed_ready_proof.data(), relayed_ready_proof.size());
    require(manager_session->Stop(5000, &error) &&
                manager_session->service_state() == PortableHelperServiceState::Removed,
            "elevated manager tears down its service after the original parent confirms WorkerReady");
    manager_session.reset();
    require(original_parent_authorization.Revoke(
                [] { return true; }, [] { return true; }, &error),
            "original parent can revoke its proxy authorization after manager shutdown");

    PortableHelperInstanceId other_instance{};
    PortableHelperConnectionId other_connection{};
    require(secure_random(other_instance.data(), other_instance.size()) &&
                secure_random(other_connection.data(), other_connection.size()),
            "scope mismatch test uses unrelated randomized instance identifiers");
    PortableHelperInstanceId wrong_instance = other_instance;
    wrong_instance[0] ^= 0xff;
    if (std::all_of(wrong_instance.begin(), wrong_instance.end(),
                    [](uint8_t value) { return value == 0; }))
        wrong_instance[1] = 1;
    PortableHelperLocalApprovalGate mismatch_gate;
    PortableHelperPendingApproval mismatch_pending;
    PortableHelperLocalApprovalReceipt mismatch_receipt;
    require(mismatch_gate.QueueRemoteRequest(
                other_instance, other_connection, parent.session_id, operations,
                &mismatch_pending, &error) &&
                mismatch_gate.Approve(
                    std::move(mismatch_pending), operations,
                    [](const PortableHelperApprovalRequestView&, uint32_t,
                       std::string*) { return true; },
                    &mismatch_receipt, &error),
            "second local receipt scopes the mismatched staging regression");
    FakeBackend mismatch_backend;
    auto wrong_stage = [parent, wrong_instance](
                           const PortableHelperInstanceId&,
                           PortableHelperServiceSpec* spec,
                           std::string* stage_error) {
        std::wstring directory, image;
        return portable_helper_staging_paths(wrong_instance, &directory, &image,
                                              stage_error) &&
            make_portable_helper_service_spec(wrong_instance, image, parent,
                                              spec, stage_error);
    };
    std::unique_ptr<PortableHelperApprovedSession> rejected;
    error.clear();
    require(!PortableHelperApprovedSession::Start(
                std::move(mismatch_receipt), mismatch_backend, wrong_stage,
                5000, &rejected, &error) && rejected != nullptr &&
                !rejected->ready() &&
                rejected->service_state() == PortableHelperServiceState::Removed &&
                mismatch_backend.events == std::vector<std::string>({"remove-image"}) &&
                error.find("outside the approved grant scope") != std::string::npos,
            "wrong staging instance is rejected and removed before SCM creation");
    rejected.reset();
}

void portable_helper_worker_supervision() {
    using namespace chast::host;
    constexpr uint32_t session = 12;
    constexpr uint32_t operations =
        static_cast<uint32_t>(PortableHelperOperation::SendKeyboardInput);
    const auto make_ready = [&](PortableHelperAuthorization& authorization,
                                uint8_t id,
                                PortableHelperGrant* grant) {
        PortableHelperInstanceId instance{};
        PortableHelperConnectionId connection{};
        instance[0] = id;
        connection[0] = static_cast<uint8_t>(id + 1);
        PortableHelperProcessIdentity worker;
        worker.process_id = 500 + id;
        worker.session_id = session;
        worker.creation_time = 90000 + id;
        worker.image_path = L"C:\\ProgramData\\Chast\\worker.exe";
        worker.user_sid = L"S-1-5-18";
        worker.logon_sid = L"S-1-5-5-0-456";
        PortableHelperSecret proof{};
        std::string error;
        require(begin_local_approval_test_grant(
                    authorization, instance, connection, session, operations,
                    grant, &error),
                "supervisor fixture creates an explicitly scoped grant");
        require(make_portable_helper_worker_ready_proof(*grant, &proof, &error) &&
                    authorization.ConfirmWorkerReady(*grant, worker, worker,
                                                     proof, &error),
                "supervisor fixture authenticates the expected worker");
        return std::pair{instance, connection};
    };

    // Fast cooperative shutdown never terminates a healthy worker, and input
    // release is sequenced after the capability gate is closed.
    PortableHelperAuthorization cooperative;
    PortableHelperGrant cooperative_grant;
    const auto [cooperative_instance, cooperative_connection] =
        make_ready(cooperative, 21, &cooperative_grant);
    std::vector<std::string> cooperative_order;
    bool cooperative_gate_closed = false;
    PortableHelperWorkerRevocationCallbacks cooperative_callbacks;
    cooperative_callbacks.request_cancellation = [&](std::string*) {
        cooperative_order.emplace_back("cancel");
        cooperative_gate_closed = !cooperative.Authorize(
            cooperative_instance, cooperative_connection, session,
            cooperative_grant.generation,
            PortableHelperOperation::SendKeyboardInput);
        return true;
    };
    cooperative_callbacks.terminate_worker = [&](std::string*) {
        cooperative_order.emplace_back("terminate");
        return true;
    };
    cooperative_callbacks.wait_for_worker_exit =
        [&](uint32_t, std::string*) {
            cooperative_order.emplace_back("wait-exit");
            return true;
        };
    cooperative_callbacks.release_input = [&](std::string*) {
        cooperative_order.emplace_back("release-input");
        return cooperative_gate_closed;
    };
    cooperative_callbacks.close_channel = [&](std::string*) {
        cooperative_order.emplace_back("close-channel");
        return true;
    };
    std::string error;
    require(revoke_portable_helper_worker(cooperative, cooperative_callbacks,
                                           100, 100, &error) &&
                cooperative_order ==
                    std::vector<std::string>{"cancel", "wait-exit",
                                             "release-input", "close-channel"} &&
                cooperative.state() ==
                    PortableHelperAuthorizationState::Revoked,
            "cooperative revocation closes the gate, releases input, then closes IPC");

    // Even when no operation is in flight, the worker itself must not remain
    // alive after revocation if it ignores the cooperative stop request.
    PortableHelperAuthorization idle_hung;
    PortableHelperGrant idle_hung_grant;
    const auto [idle_instance, idle_connection] =
        make_ready(idle_hung, 26, &idle_hung_grant);
    std::vector<std::string> idle_hung_order;
    int exit_waits = 0;
    PortableHelperWorkerRevocationCallbacks idle_hung_callbacks;
    idle_hung_callbacks.request_cancellation = [&](std::string*) {
        idle_hung_order.emplace_back("cancel");
        return true;
    };
    idle_hung_callbacks.terminate_worker = [&](std::string*) {
        idle_hung_order.emplace_back("terminate");
        return true;
    };
    idle_hung_callbacks.wait_for_worker_exit =
        [&](uint32_t, std::string*) {
            idle_hung_order.emplace_back(++exit_waits == 1 ? "grace-wait"
                                                           : "wait-exit");
            return exit_waits > 1;
        };
    idle_hung_callbacks.release_input = [&](std::string*) {
        idle_hung_order.emplace_back("release-input");
        return !idle_hung.Authorize(
            idle_instance, idle_connection, session, idle_hung_grant.generation,
            PortableHelperOperation::SendKeyboardInput);
    };
    idle_hung_callbacks.close_channel = [&](std::string*) {
        idle_hung_order.emplace_back("close-channel");
        return true;
    };
    require(revoke_portable_helper_worker(idle_hung, idle_hung_callbacks,
                                           100, 10, &error) &&
                idle_hung_order ==
                    std::vector<std::string>{"cancel", "grace-wait", "terminate",
                                             "wait-exit", "release-input",
                                             "close-channel"},
            "revocation also terminates an idle worker that ignores cooperative stop");

    // A held operation forces escalation. Releasing input is forbidden until
    // the injected process supervisor observes worker exit and the lease drains.
    PortableHelperAuthorization escalated;
    PortableHelperGrant escalated_grant;
    const auto [escalated_instance, escalated_connection] =
        make_ready(escalated, 31, &escalated_grant);
    PortableHelperAuthorization::OperationLease operation_lease;
    require(escalated.Acquire(escalated_instance, escalated_connection, session,
                              escalated_grant.generation,
                              PortableHelperOperation::SendKeyboardInput,
                              &operation_lease, &error),
            "supervisor fixture holds an in-flight input operation");
    std::mutex worker_mutex;
    std::condition_variable worker_changed;
    bool termination_requested = false;
    bool worker_exited = false;
    std::thread worker_thread(
        [lease = std::move(operation_lease), &worker_mutex, &worker_changed,
         &termination_requested, &worker_exited]() mutable {
            std::unique_lock lock(worker_mutex);
            worker_changed.wait(lock, [&] { return termination_requested; });
            lock.unlock();
            lease = PortableHelperAuthorization::OperationLease{};
            lock.lock();
            worker_exited = true;
            lock.unlock();
            worker_changed.notify_all();
        });
    std::vector<std::string> escalated_order;
    PortableHelperWorkerRevocationCallbacks escalated_callbacks;
    escalated_callbacks.request_cancellation = [&](std::string*) {
        escalated_order.emplace_back("cancel");
        return true;
    };
    escalated_callbacks.terminate_worker = [&](std::string*) {
        escalated_order.emplace_back("terminate");
        {
            std::lock_guard lock(worker_mutex);
            termination_requested = true;
        }
        worker_changed.notify_all();
        return true;
    };
    escalated_callbacks.wait_for_worker_exit =
        [&](uint32_t timeout_ms, std::string*) {
            escalated_order.emplace_back("wait-exit");
            std::unique_lock lock(worker_mutex);
            const bool exited = worker_changed.wait_for(
                lock, std::chrono::milliseconds(timeout_ms),
                [&] { return worker_exited; });
            lock.unlock();
            if (exited && worker_thread.joinable()) worker_thread.join();
            return exited;
        };
    escalated_callbacks.release_input = [&](std::string*) {
        escalated_order.emplace_back("release-input");
        return !escalated.Authorize(
            escalated_instance, escalated_connection, session,
            escalated_grant.generation,
            PortableHelperOperation::SendKeyboardInput);
    };
    escalated_callbacks.close_channel = [&](std::string*) {
        escalated_order.emplace_back("close-channel");
        return true;
    };
    require(revoke_portable_helper_worker(escalated, escalated_callbacks,
                                           20, 1000, &error) &&
                escalated_order ==
                    std::vector<std::string>{"cancel", "terminate", "wait-exit",
                                             "release-input", "close-channel"} &&
                escalated.state() == PortableHelperAuthorizationState::Revoked,
            "stuck worker is terminated and observed before operation drain and input release");
    if (worker_thread.joinable()) worker_thread.join();

    // If termination itself fails, close IPC and leave held input untouched;
    // a later supervisor retry may finish once the lease has drained.
    PortableHelperAuthorization fail_closed;
    PortableHelperGrant fail_closed_grant;
    const auto [fail_closed_instance, fail_closed_connection] =
        make_ready(fail_closed, 41, &fail_closed_grant);
    PortableHelperAuthorization::OperationLease held;
    require(fail_closed.Acquire(fail_closed_instance, fail_closed_connection,
                                session, fail_closed_grant.generation,
                                PortableHelperOperation::SendKeyboardInput,
                                &held, &error),
            "fail-closed fixture holds an operation lease");
    bool released_while_stuck = false;
    bool closed_after_termination_failure = false;
    bool worker_exited_after_retry = false;
    PortableHelperWorkerRevocationCallbacks failed_callbacks;
    failed_callbacks.request_cancellation = [](std::string*) { return true; };
    failed_callbacks.terminate_worker = [](std::string* detail) {
        if (detail != nullptr) *detail = "injected termination failure";
        return false;
    };
    failed_callbacks.wait_for_worker_exit = [&](uint32_t, std::string*) {
        return worker_exited_after_retry;
    };
    failed_callbacks.release_input = [&](std::string*) {
        released_while_stuck = true;
        return true;
    };
    failed_callbacks.close_channel = [&](std::string*) {
        closed_after_termination_failure = true;
        return true;
    };
    require(!revoke_portable_helper_worker(fail_closed, failed_callbacks,
                                            10, 10, &error) &&
                !released_while_stuck && closed_after_termination_failure &&
                fail_closed.state() ==
                    PortableHelperAuthorizationState::Revoking,
            "failed worker termination closes IPC but never releases input under a live lease");
    held = PortableHelperAuthorization::OperationLease{};
    worker_exited_after_retry = true;
    require(revoke_portable_helper_worker(fail_closed, failed_callbacks,
                                           100, 10, &error) &&
                fail_closed.state() ==
                    PortableHelperAuthorizationState::Revoked,
            "a later supervisor retry finishes cleanup once the stuck operation drains");
}

int portable_helper_manager_channel_server_child(int argc, char** argv) {
    using namespace chast::host;
    const std::string manager_mode = argc == 5 ? argv[1] : "";
    const bool wrong_capture_result_id = manager_mode ==
        "--portable-helper-manager-channel-wrong-capture-result-id-server";
    const bool invalid_capture_result_status = manager_mode ==
        "--portable-helper-manager-channel-invalid-capture-result-status-server";
    const bool invalid_capture_result_length = manager_mode ==
        "--portable-helper-manager-channel-invalid-capture-result-length-server";
    const bool malformed_capture_result = wrong_capture_result_id ||
        invalid_capture_result_status || invalid_capture_result_length;
    const bool fail_capture_retry_stop = argc == 5 && std::string(argv[1]) ==
        "--portable-helper-manager-channel-fail-capture-retry-stop-server";
    const bool slow_capture = argc == 5 && std::string(argv[1]) ==
        "--portable-helper-manager-channel-slow-capture-server";
    const bool fail_capture = fail_capture_retry_stop ||
        (argc == 5 && std::string(argv[1]) ==
            "--portable-helper-manager-channel-fail-capture-server");
    const bool fail_stop = argc == 5 && std::string(argv[1]) ==
        "--portable-helper-manager-channel-fail-stop-server";
    const bool retry_stop = fail_capture_retry_stop ||
        (argc == 5 && std::string(argv[1]) ==
            "--portable-helper-manager-channel-retry-stop-server");
    const bool delayed_exit = argc == 5 && std::string(argv[1]) ==
        "--portable-helper-manager-channel-delayed-exit-server";
    const bool slow_start = argc == 5 && std::string(argv[1]) ==
        "--portable-helper-manager-channel-slow-start-server";
    if (argc != 5) return 2;
    if (argc == 5 && std::string(argv[1]) !=
            "--portable-helper-manager-channel-server" && !slow_capture &&
            !fail_capture && !fail_stop && !retry_stop && !delayed_exit &&
            !slow_start && !malformed_capture_result)
        return 2;
    std::vector<uint8_t> instance_bytes;
    if (!chast::hex_decode(argv[2], instance_bytes) ||
        instance_bytes.size() != kPortableHelperInstanceIdBytes)
        return 3;
    PortableHelperInstanceId instance{};
    std::copy(instance_bytes.begin(), instance_bytes.end(), instance.begin());

    uint32_t parent_pid = 0;
    uint64_t parent_creation = 0;
    try {
        parent_pid = static_cast<uint32_t>(std::stoul(argv[3]));
        parent_creation = std::stoull(argv[4]);
    } catch (...) {
        return 4;
    }
    PortableHelperProcessIdentity parent, current;
    std::string error;
    if (!query_portable_helper_process_identity(parent_pid, &parent, &error) ||
        parent.creation_time != parent_creation ||
        !current_portable_helper_process_identity(&current, &error) ||
        parent.session_id == 0 || parent.session_id != current.session_id ||
        _wcsicmp(parent.image_path.c_str(), current.image_path.c_str()) != 0)
        return 5;
    auto pipe = PortableHelperPipe::ConnectManagerClient(instance, parent,
                                                          5000, &error);
    if (!pipe) return 6;

    HANDLE capture_started_event = nullptr;
    if (slow_capture) {
        const std::wstring event_name =
            L"Local\\ChastPortableHelperSlowCapture_" + widen(argv[2]);
        capture_started_event = OpenEventW(EVENT_MODIFY_STATE, FALSE,
                                            event_name.c_str());
        if (capture_started_event == nullptr) return 7;
    }
    HANDLE startup_started_event = nullptr;
    if (slow_start) {
        const std::wstring event_name =
            L"Local\\ChastPortableHelperSlowStart_" + widen(argv[2]);
        startup_started_event = OpenEventW(EVENT_MODIFY_STATE, FALSE,
                                            event_name.c_str());
        if (startup_started_event == nullptr) return 8;
    }
    HANDLE capture_failed_event = nullptr;
    if (fail_capture) {
        const std::wstring event_name =
            L"Local\\ChastPortableHelperCaptureFailure_" + widen(argv[2]);
        capture_failed_event = OpenEventW(EVENT_MODIFY_STATE, FALSE,
                                           event_name.c_str());
        if (capture_failed_event == nullptr) return 17;
    }

    PortableHelperAuthorization manager_authorization;
    if (malformed_capture_result) {
        uint64_t start_request_id = 0;
        PortableHelperGrant grant;
        PortableHelperSecret proof{};
        if (!receive_portable_helper_manager_start(
                *pipe, current.session_id, 5000, &start_request_id, &grant,
                &error) ||
            !manager_authorization.AcceptParentAuthorizedGrant(
                grant, current.session_id, &error) ||
            !make_portable_helper_worker_ready_proof(grant, &proof, &error) ||
            !manager_authorization.ConfirmBrokerManagedWorkerReady(
                grant, proof, &error) ||
            !send_portable_helper_manager_ready(
                *pipe, start_request_id, true, &proof, 5000, &error)) {
            SecureZeroMemory(proof.data(), proof.size());
            return 18;
        }
        SecureZeroMemory(proof.data(), proof.size());
        PortableHelperMessage request;
        if (!pipe->Receive(&request, 5000, &error) ||
            request.type !=
                PortableHelperMessageType::ManagerCaptureFrameRequest ||
            request.request_id == 0 || !request.payload.empty() ||
            request.request_id == (std::numeric_limits<uint64_t>::max)())
            return 19;
        PortableHelperMessage malformed;
        malformed.type = PortableHelperMessageType::ManagerCaptureFrameResult;
        malformed.request_id = wrong_capture_result_id
            ? request.request_id + 1 : request.request_id;
        malformed.payload = invalid_capture_result_status
            ? std::vector<uint8_t>{2}
            : invalid_capture_result_length
                ? std::vector<uint8_t>{1, 0}
                : std::vector<uint8_t>{1};
        if (!pipe->Send(std::move(malformed), 5000, &error)) return 20;
        if (!manager_authorization.Revoke([] { return true; },
                                         [] { return true; }, &error))
            return 21;
        return 0;
    }
    const auto start_session = [&manager_authorization, &current, slow_start,
                                startup_started_event](
        const PortableHelperGrant& grant, PortableHelperSecret* proof,
        std::string* start_error) {
        if (!manager_authorization.AcceptParentAuthorizedGrant(
                grant, current.session_id, start_error) ||
            !make_portable_helper_worker_ready_proof(grant, proof,
                                                       start_error) ||
            !manager_authorization.ConfirmBrokerManagedWorkerReady(
                grant, *proof, start_error))
            return false;
        if (slow_start) {
            SetEvent(startup_started_event);
            Sleep(1500);
        }
        return true;
    };
    unsigned stop_attempts = 0;
    const auto stop_session = [&](std::string* stop_error) {
        ++stop_attempts;
        if (retry_stop && stop_attempts == 1) {
            if (stop_error != nullptr) *stop_error = "injected temporary cleanup failure";
            return false;
        }
        if (retry_stop && stop_attempts == 2)
            throw std::runtime_error("injected temporary cleanup exception");
        if (fail_stop) {
            if (stop_error != nullptr)
                *stop_error = "injected manager cleanup rejection";
            return false;
        }
        return manager_authorization.Revoke([] { return true; },
                                           [] { return true; }, stop_error);
    };
    const auto capture_frame = [capture_started_event, capture_failed_event,
                                fail_capture](uint64_t, uint32_t,
                                  PortableHelperCapturedFrame* frame,
                                  std::string* capture_error) {
        if (fail_capture) {
            SetEvent(capture_failed_event);
            if (capture_error != nullptr)
                *capture_error = "injected manager capture device failure";
            return false;
        }
        if (frame == nullptr) {
            if (capture_error != nullptr)
                *capture_error = "missing test frame output";
            return false;
        }
        if (capture_started_event != nullptr) {
            SetEvent(capture_started_event);
            Sleep(1500);
        }
        frame->width = 2;
        frame->height = 2;
        frame->frame_number = 17;
        frame->png = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
        return true;
    };
    const auto input_event = [](uint64_t, const chast::InputEvent& event,
                                uint32_t, std::string* input_error) {
        if (event.kind == chast::InputKind::Key &&
            event.key.action == chast::KeyAction::Down &&
            event.key.hid_usage == 0x04)
            return true;
        if (input_error != nullptr)
            *input_error = "unexpected test input event";
        return false;
    };
    const bool served = run_portable_helper_manager_control_channel(
        *pipe, current.session_id, 5000, start_session, stop_session,
        &error, capture_frame, input_event);
    if (capture_started_event != nullptr) CloseHandle(capture_started_event);
    if (startup_started_event != nullptr) CloseHandle(startup_started_event);
    if (capture_failed_event != nullptr) CloseHandle(capture_failed_event);
    if ((retry_stop || fail_stop) && stop_attempts != 3) return 11;
    if (retry_stop && manager_authorization.state() !=
            PortableHelperAuthorizationState::Revoked) return 12;
    if (slow_start &&
        (stop_attempts != 1 || manager_authorization.state() !=
            PortableHelperAuthorizationState::Revoked)) return 15;
    if (fail_capture && !retry_stop &&
        (stop_attempts != 1 || manager_authorization.state() !=
            PortableHelperAuthorizationState::Revoked)) return 16;
    if (delayed_exit && served) {
        const std::wstring event_name = L"Local\\ChastPortableHelperExit_" + widen(argv[2]);
        HANDLE exit_allowed = OpenEventW(SYNCHRONIZE, FALSE, event_name.c_str());
        if (exit_allowed == nullptr) return 13;
        const DWORD waited = WaitForSingleObject(exit_allowed, 10000);
        CloseHandle(exit_allowed);
        if (waited != WAIT_OBJECT_0 || stop_attempts != 1) return 14;
    }
    return served ? 0 : 10;
}

int portable_helper_control_server_child(int argc, char** argv) {
    using namespace chast::host;
    const bool worker_control_server = argc == 5 &&
        std::string(argv[1]) == "--portable-helper-worker-control-server";
    const bool worker_no_release_control_server = argc == 5 &&
        std::string(argv[1]) ==
            "--portable-helper-worker-no-release-control-server";
    const bool worker_unvalidated_input_control_server = argc == 5 &&
        std::string(argv[1]) ==
            "--portable-helper-worker-unvalidated-input-control-server";
    const bool worker_retry_cleanup_control_server = argc == 5 &&
        std::string(argv[1]) ==
            "--portable-helper-worker-retry-cleanup-control-server";
    const bool basic_control_server = argc == 5 &&
        std::string(argv[1]) == "--portable-helper-control-server";
    const bool negative_input_control_server = argc == 5 &&
        std::string(argv[1]) ==
            "--portable-helper-negative-input-control-server";
    if (!worker_control_server && !worker_no_release_control_server &&
        !worker_unvalidated_input_control_server &&
        !worker_retry_cleanup_control_server &&
        !basic_control_server && !negative_input_control_server)
        return 2;
    std::vector<uint8_t> bytes;
    if (!chast::hex_decode(argv[2], bytes) ||
        bytes.size() != chast::host::kPortableHelperInstanceIdBytes)
        return 3;
    chast::host::PortableHelperInstanceId instance{};
    std::copy(bytes.begin(), bytes.end(), instance.begin());
    const uint32_t parent_pid = static_cast<uint32_t>(std::stoul(argv[3]));
    const uint64_t parent_creation = std::stoull(argv[4]);
    chast::host::PortableHelperProcessIdentity parent;
    std::string error;
    if (!chast::host::query_portable_helper_process_identity(
            parent_pid, &parent, &error) ||
        parent.creation_time != parent_creation)
        return 4;
    auto pipe = chast::host::PortableHelperPipe::CreateServer(
        instance, parent.logon_sid, &error);
    if (!pipe) return 5;
    HANDLE parent_process = OpenProcess(SYNCHRONIZE, FALSE, parent_pid);
    HANDLE stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (parent_process == nullptr || stop_event == nullptr) {
        if (parent_process != nullptr) CloseHandle(parent_process);
        if (stop_event != nullptr) CloseHandle(stop_event);
        return 6;
    }
    std::unique_ptr<chast::host::PortableHelperServiceSessionWorker>
        session_worker;
    auto cleanup_attempts = std::make_shared<std::atomic<unsigned>>(0);
    chast::host::PortableHelperServiceControlRequestHandler request_handler;
    if (worker_control_server || worker_no_release_control_server ||
        worker_unvalidated_input_control_server ||
        worker_retry_cleanup_control_server) {
        chast::host::PortableHelperServiceSpec spec;
        spec.instance_id = instance;
        spec.executable_path = executable_path();
        spec.service_name = chast::host::portable_helper_service_name(instance);
        spec.parent = parent;
        chast::host::PortableHelperProcessIdentity broker;
        if (!chast::host::current_portable_helper_process_identity(
                &broker, &error)) {
            CloseHandle(parent_process);
            CloseHandle(stop_event);
            return 7;
        }
        const std::wstring executable = spec.executable_path;
        auto launcher = [executable, broker](
            const chast::host::PortableHelperServiceSpec& launch_spec,
            const chast::host::PortableHelperGrant& grant, HANDLE* process,
            std::string* launch_error) {
            const std::wstring command = L"\"" + executable +
                L"\" --portable-helper-session-worker-auth-client " +
                widen(hex_encode(launch_spec.instance_id.data(),
                                 launch_spec.instance_id.size())) + L" " +
                widen(hex_encode(grant.connection_id.data(),
                                 grant.connection_id.size())) + L" " +
                std::to_wstring(broker.process_id) + L" " +
                std::to_wstring(broker.creation_time);
            std::vector<wchar_t> command_line(command.begin(), command.end());
            command_line.push_back(L'\0');
            STARTUPINFOW startup{sizeof(startup)};
            PROCESS_INFORMATION created{};
            if (!CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                                nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                                nullptr, &startup, &created)) {
                if (launch_error != nullptr)
                    *launch_error = "cannot launch isolated service worker peer";
                return false;
            }
            CloseHandle(created.hThread);
            *process = created.hProcess;
            return true;
        };
        if (worker_no_release_control_server) {
            session_worker =
                std::make_unique<chast::host::PortableHelperServiceSessionWorker>(
                    std::move(spec), std::move(launcher));
        } else {
            session_worker =
                std::make_unique<chast::host::PortableHelperServiceSessionWorker>(
                    std::move(spec), std::move(launcher),
                    [cleanup_attempts, worker_retry_cleanup_control_server](
                        const chast::host::PortableHelperGrant&,
                        std::string* cleanup_error) {
                        if (worker_retry_cleanup_control_server &&
                            cleanup_attempts->fetch_add(1) == 0) {
                            if (cleanup_error != nullptr)
                                *cleanup_error = "injected first cleanup failure";
                            return false;
                        }
                        return true;
                    },
                    !worker_unvalidated_input_control_server);
        }
        request_handler = [&session_worker, worker_retry_cleanup_control_server](
            chast::host::PortableHelperPipe& control,
            const chast::host::PortableHelperMessage& request,
            bool* stop_service, std::string* handler_error) {
            const bool handled = session_worker->HandleControlRequest(
                control, request, stop_service, handler_error);
            if (worker_retry_cleanup_control_server && handler_error != nullptr &&
                !handler_error->empty())
                std::fprintf(stderr, "cleanup-retry helper: %s\n",
                             handler_error->c_str());
            return handled;
        };
    } else if (negative_input_control_server) {
        request_handler = [](chast::host::PortableHelperPipe& control,
                            const chast::host::PortableHelperMessage& request,
                            bool* stop_service, std::string* handler_error) {
            if (stop_service == nullptr ||
                request.type != chast::host::PortableHelperMessageType::InputEventRequest ||
                request.request_id == 0) {
                if (handler_error != nullptr)
                    *handler_error = "negative-input test server received an unexpected request";
                return false;
            }
            *stop_service = false;
            chast::host::PortableHelperMessage acknowledgement;
            acknowledgement.type =
                chast::host::PortableHelperMessageType::Acknowledgement;
            acknowledgement.request_id = request.request_id;
            acknowledgement.payload = {0};
            return control.Send(std::move(acknowledgement), 5000,
                                handler_error);
        };
    }
    const bool ok = chast::host::run_portable_helper_service_control_channel(
        std::move(pipe), parent, parent_process, stop_event,
        [stop_event] { SetEvent(stop_event); }, &error,
        std::move(request_handler));
    if (session_worker) {
        std::string cleanup_error;
        if (!session_worker->Shutdown(&cleanup_error)) {
            CloseHandle(parent_process);
            CloseHandle(stop_event);
            return 8;
        }
    }
    if (worker_retry_cleanup_control_server &&
        cleanup_attempts->load() != 2) {
        CloseHandle(parent_process);
        CloseHandle(stop_event);
        return 9;
    }
    CloseHandle(parent_process);
    CloseHandle(stop_event);
    return ok ? 0 : 7;
}

int portable_helper_pipe_child(int argc, char** argv) {
    const bool session_worker_client = argc == 6 &&
        std::string(argv[1]) == "--portable-helper-session-worker-client";
    const bool session_worker_auth_client = argc == 6 &&
        std::string(argv[1]) == "--portable-helper-session-worker-auth-client";
    const bool session_worker_bad_ready_client = argc == 6 &&
        std::string(argv[1]) == "--portable-helper-session-worker-bad-ready-client";
    const bool session_worker_no_stop_ack_client = argc == 6 &&
        std::string(argv[1]) ==
            "--portable-helper-session-worker-no-stop-ack-client";
    const bool session_worker_mode =
        session_worker_client || session_worker_auth_client ||
        session_worker_bad_ready_client || session_worker_no_stop_ack_client;
    const bool authorization_client = argc == 5 &&
        std::string(argv[1]) == "--portable-helper-auth-client";
    const bool supervised_worker = argc == 5 &&
        std::string(argv[1]) == "--portable-helper-supervisor-client";
    const bool reject_server_identity = argc == 6 &&
        std::string(argv[5]) == "--reject-server-logon-sid";
    const bool idle_client = argc == 6 &&
        std::string(argv[5]) == "--idle-pipe-client";
    if ((!session_worker_mode && argc != 5 && !reject_server_identity &&
         !idle_client) || (session_worker_mode && argc != 6))
        return 2;
    std::vector<uint8_t> instance_bytes;
    if (!chast::hex_decode(argv[2], instance_bytes) ||
        instance_bytes.size() != chast::host::kPortableHelperInstanceIdBytes)
        return 3;
    chast::host::PortableHelperInstanceId instance_id{};
    std::copy(instance_bytes.begin(), instance_bytes.end(), instance_id.begin());
    chast::host::PortableHelperInstanceId connection_id{};
    if (session_worker_mode) {
        std::vector<uint8_t> connection_bytes;
        if (!chast::hex_decode(argv[3], connection_bytes) ||
            connection_bytes.size() !=
                chast::host::kPortableHelperInstanceIdBytes)
            return 3;
        std::copy(connection_bytes.begin(), connection_bytes.end(),
                  connection_id.begin());
    }
    const int parent_pid_index = session_worker_mode ? 4 : 3;
    const int parent_creation_index = session_worker_mode ? 5 : 4;
    const uint32_t parent_pid =
        static_cast<uint32_t>(std::stoul(argv[parent_pid_index]));
    const uint64_t parent_creation =
        std::stoull(argv[parent_creation_index]);
    chast::host::PortableHelperProcessIdentity parent;
    std::string error;
    if (!chast::host::query_portable_helper_process_identity(
            parent_pid, &parent, &error) ||
        parent.creation_time != parent_creation)
        return 4;
    if (reject_server_identity) parent.logon_sid += L"-forged";
    auto pipe = session_worker_mode
        ? chast::host::PortableHelperPipe::ConnectSessionWorkerClient(
              instance_id, connection_id, parent, 5000, &error)
        : chast::host::PortableHelperPipe::ConnectClient(
              instance_id, parent, 5000, &error);
    if (reject_server_identity) return pipe ? 8 : 0;
    if (idle_client) {
        if (!pipe) return 9;
        Sleep(500);
        return 0;
    }
    if (!pipe) {
        std::fprintf(stderr, "portable pipe child connect: %s\n", error.c_str());
        return 5;
    }
    if (session_worker_auth_client) {
        chast::host::PortableHelperSessionWorkerLaunchArguments launch_arguments;
        launch_arguments.instance_id = instance_id;
        launch_arguments.connection_id = connection_id;
        launch_arguments.broker_process_id = parent.process_id;
        launch_arguments.broker_creation_time = parent.creation_time;
        chast::host::PortableHelperGrant grant;
        chast::host::PortableHelperProcessIdentity worker;
        chast::host::PortableHelperProcessIdentity authenticated_broker;
        chast::host::PortableHelperAuthorization worker_authorization;
        // This child is an ordinary interactive test process, not the
        // Session-0 SYSTEM broker required by the product import routine.
        // Exercise the coordinator's grant/WorkerReady exchange with a test
        // peer while preserving the production broker identity checks.
        if (!chast::host::current_portable_helper_process_identity(
                &worker, &error) ||
            !pipe->AuthenticatedPeer(&authenticated_broker, &error) ||
            authenticated_broker.process_id != parent.process_id ||
            authenticated_broker.creation_time != parent.creation_time ||
            authenticated_broker.session_id != parent.session_id ||
            authenticated_broker.user_sid != parent.user_sid ||
            authenticated_broker.logon_sid != parent.logon_sid ||
            !chast::host::receive_portable_helper_grant(
                *pipe, &grant, 5000, &error) ||
            grant.instance_id != launch_arguments.instance_id ||
            grant.connection_id != launch_arguments.connection_id ||
            grant.windows_session_id != worker.session_id ||
            grant.generation == 0 ||
            !worker_authorization.AcceptWorkerGrant(
                grant, worker.session_id, &error) ||
            !worker_authorization.Authorize(
                instance_id, connection_id, worker.session_id,
                grant.generation,
                chast::host::PortableHelperOperation::CaptureFrames) ||
            !worker_authorization.Authorize(
                instance_id, connection_id, worker.session_id,
                grant.generation,
                chast::host::PortableHelperOperation::SendKeyboardInput) ||
            grant.windows_session_id != parent.session_id ||
            grant.windows_session_id != worker.session_id) {
            std::fprintf(stderr, "portable session worker handshake: %s\n",
                         error.c_str());
            return 18;
        }
        class SessionLoopCapturer final : public chast::IDxgiCapturer {
         public:
          SessionLoopCapturer() {
            frame_.cpu_bgra = std::make_shared<const std::vector<uint8_t>>(
                std::vector<uint8_t>{0, 0, 255, 255, 0, 255, 0, 255,
                                     255, 0, 0, 255, 255, 255, 255, 255});
            frame_.cpu_image = true;
            frame_.width = 2;
            frame_.height = 2;
            frame_.format = DXGI_FORMAT_B8G8R8A8_UNORM;
            frame_.frame_number = 23;
          }
          chast::CaptureResult capture(std::chrono::milliseconds) override {
            return chast::CaptureResult::Frame;
          }
          const chast::FrameInfo& frame() const override { return frame_; }
          const chast::CursorInfo& cursor() const override { return cursor_; }
          const chast::DisplayInfo& display() const override { return display_; }
          chast::AdapterDevice adapter_device() const override { return {}; }
          chast::Error reinitialize() override { return chast::Error::success(); }
          chast::Error set_nv12_scale(UINT) override { return chast::Error::success(); }
          const chast::Error& last_error() const override { return error_; }

         private:
          chast::FrameInfo frame_;
          chast::CursorInfo cursor_;
          chast::DisplayInfo display_;
          chast::Error error_ = chast::Error::success();
        } capturer;
        auto injector = chast::InputInjector::create(true, &error);
        if (!injector ||
            !chast::host::run_portable_helper_session_worker_request_loop(
                *pipe, worker_authorization, grant, &capturer, injector.get(),
                &error)) {
            std::fprintf(stderr, "portable session worker request loop: %s\n",
                         error.c_str());
            return 19;
        }
        return 0;
    }
    if (session_worker_no_stop_ack_client) {
        chast::host::PortableHelperMessage stop;
        return pipe->Receive(&stop, 5000, &error) &&
                       stop.type == chast::host::PortableHelperMessageType::Stop &&
                       stop.request_id != 0 && stop.payload.empty()
                   ? 0
                   : 23;
    }
    if (session_worker_bad_ready_client) {
        chast::host::PortableHelperGrant grant;
        if (!chast::host::receive_portable_helper_grant(*pipe, &grant, 5000,
                                                        &error))
            return 20;
        chast::host::PortableHelperMessage forged;
        forged.type = chast::host::PortableHelperMessageType::WorkerReady;
        forged.instance_id = grant.instance_id;
        forged.request_id = grant.generation;
        forged.payload.assign(chast::host::PortableHelperSecret{}.size(), 0xa5);
        if (!pipe->Send(std::move(forged), 5000, &error)) return 21;
        Sleep(10000);
        return 22;
    }
    if (authorization_client || supervised_worker) {
        chast::host::PortableHelperGrant grant;
        if (!chast::host::receive_portable_helper_grant(*pipe, &grant, 5000,
                                                        &error) ||
            !chast::host::send_portable_helper_worker_ready(*pipe, grant, 5000,
                                                            &error)) {
            std::fprintf(stderr, "portable authorization child: %s\n",
                         error.c_str());
            return 10;
        }
        chast::InputEvent key;
        key.kind = chast::InputKind::Key;
        key.key.action = chast::KeyAction::Down;
        key.key.hid_usage = 0x04;
        chast::host::PortableHelperMessage request;
        request.type = chast::host::PortableHelperMessageType::InputEventRequest;
        request.instance_id = grant.instance_id;
        request.request_id = 177;
        request.payload.insert(request.payload.end(), grant.connection_id.begin(),
                               grant.connection_id.end());
        for (unsigned shift = 0; shift < 64; shift += 8)
            request.payload.push_back(static_cast<uint8_t>(grant.generation >> shift));
        for (unsigned shift = 0; shift < 32; shift += 8)
            request.payload.push_back(
                static_cast<uint8_t>(grant.windows_session_id >> shift));
        auto input_payload = chast::make_input_event_payload(key);
        request.payload.insert(request.payload.end(), input_payload.begin(),
                               input_payload.end());
        if (!pipe->Send(std::move(request), 5000, &error)) {
            std::fprintf(stderr, "portable authorization child input: %s\n",
                         error.c_str());
            return 11;
        }
        chast::host::PortableHelperMessage acknowledgement;
        if (!pipe->Receive(&acknowledgement, 5000, &error) ||
            acknowledgement.type !=
                chast::host::PortableHelperMessageType::Acknowledgement ||
            acknowledgement.request_id != 177 ||
            acknowledgement.payload != std::vector<uint8_t>{1})
            return 12;
        chast::host::PortableHelperMessage capture_request;
        std::vector<uint8_t> expected_scope(grant.connection_id.begin(),
                                            grant.connection_id.end());
        for (unsigned shift = 0; shift < 64; shift += 8)
            expected_scope.push_back(
                static_cast<uint8_t>(grant.generation >> shift));
        for (unsigned shift = 0; shift < 32; shift += 8)
            expected_scope.push_back(
                static_cast<uint8_t>(grant.windows_session_id >> shift));
        if (!pipe->Receive(&capture_request, 5000, &error) ||
            capture_request.type !=
                chast::host::PortableHelperMessageType::CaptureFrameRequest ||
            capture_request.request_id != 178 ||
            capture_request.payload != expected_scope)
            return 13;
        chast::host::PortableHelperMessage capture_ack;
        capture_ack.type =
            chast::host::PortableHelperMessageType::Acknowledgement;
        capture_ack.request_id = 178;
        capture_ack.payload = {2};
        if (!pipe->Send(std::move(capture_ack), 5000, &error)) return 14;
        chast::host::PortableHelperMessage forwarded_input;
        std::vector<uint8_t> expected_input = expected_scope;
        expected_input.insert(expected_input.end(), input_payload.begin(),
                              input_payload.end());
        if (!pipe->Receive(&forwarded_input, 5000, &error) ||
            forwarded_input.type !=
                chast::host::PortableHelperMessageType::InputEventRequest ||
            forwarded_input.request_id != 179 ||
            forwarded_input.payload != expected_input)
            return 15;
        chast::host::PortableHelperMessage input_ack;
        input_ack.type =
            chast::host::PortableHelperMessageType::Acknowledgement;
        input_ack.request_id = 179;
        input_ack.payload = {3};
        if (!pipe->Send(std::move(input_ack), 5000, &error)) return 16;
        if (supervised_worker) {
            chast::host::PortableHelperMessage stop;
            if (!pipe->Receive(&stop, 5000, &error) ||
                stop.type != chast::host::PortableHelperMessageType::Stop)
                return 17;
            chast::host::PortableHelperMessage stop_ack;
            stop_ack.type =
                chast::host::PortableHelperMessageType::Acknowledgement;
            stop_ack.request_id = stop.request_id;
            stop_ack.payload = {1};
            return pipe->Send(std::move(stop_ack), 5000, &error) ? 0 : 18;
        }
        return 0;
    }
    chast::host::PortableHelperMessage message;
    if (!pipe->Receive(&message, 5000, &error) ||
        message.type != chast::host::PortableHelperMessageType::ServiceChallenge ||
        message.request_id != 77 || message.payload != std::vector<uint8_t>{1, 2, 3})
        return 6;
    message = {};
    message.type = chast::host::PortableHelperMessageType::Acknowledgement;
    message.request_id = 77;
    message.payload = {4, 5, 6};
    if (!pipe->Send(std::move(message), 5000, &error)) {
        std::fprintf(stderr, "portable pipe child send: %s\n", error.c_str());
        return 7;
    }
    if (session_worker_client) {
        chast::host::PortableHelperMessage transfer_begin;
        if (!pipe->Receive(&transfer_begin, 5000, &error) ||
            transfer_begin.type !=
                chast::host::PortableHelperMessageType::Acknowledgement ||
            transfer_begin.request_id != 78 ||
            transfer_begin.payload.size() != 4)
            return 8;
        const uint32_t chunk_count =
            static_cast<uint32_t>(transfer_begin.payload[0]) |
            (static_cast<uint32_t>(transfer_begin.payload[1]) << 8) |
            (static_cast<uint32_t>(transfer_begin.payload[2]) << 16) |
            (static_cast<uint32_t>(transfer_begin.payload[3]) << 24);
        if (chunk_count < 2 || chunk_count > 128) return 9;
        chast::host::PortableHelperMessage transfer_ready;
        transfer_ready.type =
            chast::host::PortableHelperMessageType::Acknowledgement;
        transfer_ready.request_id = 78;
        transfer_ready.payload = {1};
        if (!pipe->Send(std::move(transfer_ready), 5000, &error)) return 10;
        std::vector<chast::host::PortableHelperMessage> chunks;
        chunks.reserve(chunk_count);
        for (uint32_t index = 0; index < chunk_count; ++index) {
            chast::host::PortableHelperMessage chunk;
            if (!pipe->Receive(&chunk, 5000, &error) ||
                chunk.type !=
                    chast::host::PortableHelperMessageType::CaptureFrameChunk ||
                chunk.request_id != 79)
                return 11;
            chunks.push_back(std::move(chunk));
        }
        for (auto& chunk : chunks) {
            if (!pipe->Send(std::move(chunk), 5000, &error)) return 12;
        }
    }
    return 0;
}

void portable_helper_service_channel_transport() {
    using namespace chast::host;
    PortableHelperProcessIdentity parent;
    std::wstring logon_sid;
    std::string error;
    require(current_portable_helper_process_identity(&parent, &error) &&
                parent.session_id != 0 &&
                current_portable_helper_logon_sid(&logon_sid, &error) &&
                logon_sid == parent.logon_sid,
            "control-channel test captures its exact interactive parent identity");
    PortableHelperInstanceId instance{};
    require(secure_random(instance.data(), instance.size()),
            "control-channel test generates a unique endpoint instance");
    const auto executable = executable_path();
    const std::wstring command = L"\"" + executable +
        L"\" --portable-helper-control-server " +
        widen(hex_encode(instance.data(), instance.size())) + L" " +
        std::to_wstring(parent.process_id) + L" " +
        std::to_wstring(parent.creation_time);
    std::vector<wchar_t> command_line(command.begin(), command.end());
    command_line.push_back(L'\0');
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    require(CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                           nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                           &startup, &child) != FALSE,
            "launch an isolated helper control-channel server process");
    CloseHandle(child.hThread);
    const auto stop_child = [&] {
        if (WaitForSingleObject(child.hProcess, 0) != WAIT_OBJECT_0)
            TerminateProcess(child.hProcess, ERROR_CANCELLED);
        WaitForSingleObject(child.hProcess, 5000);
    };
    const auto check_child = [&](bool condition, const char* message) {
        if (condition) {
            std::printf("ok   %s\n", message);
            return;
        }
        stop_child();
        CloseHandle(child.hProcess);
        child.hProcess = nullptr;
        require(false, message);
    };

    PortableHelperProcessIdentity expected_server;
    check_child(query_portable_helper_process_identity(
                    child.dwProcessId, &expected_server, &error),
                "control-channel test queries the server process identity");
    auto client = PortableHelperPipe::ConnectClient(instance, expected_server,
                                                     5000, &error);
    check_child(client != nullptr,
                "host connects only to the exact local helper process");

    PortableHelperMessage status;
    status.type = PortableHelperMessageType::Status;
    status.request_id = 10;
    check_child(client->Send(std::move(status), 5000, &error),
                "host sends a status request over the authenticated pipe");
    PortableHelperMessage response;
    check_child(client->Receive(&response, 5000, &error) &&
                    response.type == PortableHelperMessageType::Acknowledgement &&
                    response.request_id == 10 &&
                    response.payload == std::vector<uint8_t>{1},
                "service acknowledges the status request with the correlated ID");

    PortableHelperMessage stop;
    stop.type = PortableHelperMessageType::Stop;
    stop.request_id = 11;
    check_child(client->Send(std::move(stop), 5000, &error),
                "host requests orderly helper shutdown");
    check_child(client->Receive(&response, 5000, &error) &&
                    response.type == PortableHelperMessageType::Acknowledgement &&
                    response.request_id == 11 &&
                    response.payload == std::vector<uint8_t>{1},
                "service acknowledges Stop before leaving its control loop");
    client.reset();
    check_child(WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0,
                "authenticated Stop causes the isolated helper service to exit");
    DWORD exit_code = 1;
    check_child(GetExitCodeProcess(child.hProcess, &exit_code) && exit_code == 0,
                "helper control server exits successfully after orderly stop");
    CloseHandle(child.hProcess);
    child.hProcess = nullptr;
}

void exercise_portable_helper_manager_channel(bool retry_cleanup,
                                              bool disconnect,
                                              bool disconnect_during_start = false,
                                              uint8_t malformed_capture_result_mode = 0) {
    using namespace chast::host;
    PortableHelperProcessIdentity parent;
    std::string error;
    require(current_portable_helper_process_identity(&parent, &error) &&
                parent.session_id != 0,
            "manager-channel test captures the interactive host identity");

    PortableHelperInstanceId instance{};
    PortableHelperConnectionId connection{};
    require(secure_random(instance.data(), instance.size()) &&
                secure_random(connection.data(), connection.size()),
            "manager-channel test creates fresh instance and connection scopes");
    PortableHelperAuthorization authorization;
    PortableHelperGrant grant;
    const uint32_t operations = static_cast<uint32_t>(
        PortableHelperOperation::CaptureFrames) |
        static_cast<uint32_t>(PortableHelperOperation::SendKeyboardInput);
    require(begin_local_approval_test_grant(
                authorization, instance, connection, parent.session_id,
                operations, &grant, &error),
            "manager-channel test mints a grant only through local approval");

    std::wstring authorized_logon_sid;
    require(current_portable_helper_logon_sid(&authorized_logon_sid, &error),
            "manager-channel endpoint is restricted to the host logon SID");
    auto server = PortableHelperPipe::CreateManagerServer(
        instance, authorized_logon_sid, &error);
    require(server != nullptr &&
                PortableHelperPipe::ManagerEndpointName(instance) !=
                    PortableHelperPipe::EndpointName(instance) &&
                PortableHelperPipe::ManagerEndpointName(instance) !=
                    PortableHelperPipe::SessionWorkerEndpointName(instance,
                                                                  connection),
            "manager bootstrap uses a separate instance-derived pipe endpoint");
    if (!server) return;

    HANDLE startup_started_event = nullptr;
    if (disconnect_during_start) {
        const std::wstring event_name = L"Local\\ChastPortableHelperSlowStart_" +
            widen(hex_encode(instance.data(), instance.size()));
        startup_started_event = CreateEventW(nullptr, TRUE, FALSE,
                                              event_name.c_str());
        require(startup_started_event != nullptr,
                "manager startup-disconnect test creates a child-visible barrier");
        if (startup_started_event == nullptr) return;
    }

    const auto executable = executable_path();
    const wchar_t* malformed_capture_mode = nullptr;
    switch (malformed_capture_result_mode) {
      case 1:
        malformed_capture_mode =
            L"--portable-helper-manager-channel-wrong-capture-result-id-server ";
        break;
      case 2:
        malformed_capture_mode =
            L"--portable-helper-manager-channel-invalid-capture-result-status-server ";
        break;
      case 3:
        malformed_capture_mode =
            L"--portable-helper-manager-channel-invalid-capture-result-length-server ";
        break;
      default:
        break;
    }
    const std::wstring command = L"\"" + executable + L"\" " +
        (disconnect_during_start
            ? L"--portable-helper-manager-channel-slow-start-server "
            : malformed_capture_mode != nullptr
                ? malformed_capture_mode
                : retry_cleanup
                ? L"--portable-helper-manager-channel-retry-stop-server "
                : L"--portable-helper-manager-channel-server ") +
        widen(hex_encode(instance.data(), instance.size())) + L" " +
        std::to_wstring(parent.process_id) + L" " +
        std::to_wstring(parent.creation_time);
    std::vector<wchar_t> command_line(command.begin(), command.end());
    command_line.push_back(L'\0');
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    require(CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                           nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                           &startup, &child) != FALSE,
            "launch an isolated manager-channel peer process");
    if (child.hProcess == nullptr) return;
    CloseHandle(child.hThread);
    const auto stop_child = [&] {
        if (WaitForSingleObject(child.hProcess, 0) != WAIT_OBJECT_0)
            (void)TerminateProcess(child.hProcess, ERROR_CANCELLED);
        (void)WaitForSingleObject(child.hProcess, 5000);
    };
    const auto check_child = [&](bool condition, const char* message) {
        if (condition) {
            std::printf("ok   %s\n", message);
            return;
        }
        stop_child();
        CloseHandle(child.hProcess);
        child.hProcess = nullptr;
        require(false, message);
    };

    PortableHelperProcessIdentity manager;
    check_child(query_portable_helper_process_identity(
                    child.dwProcessId, &manager, &error) &&
                    manager.session_id == parent.session_id &&
                    manager.user_sid == parent.user_sid &&
                    manager.logon_sid == parent.logon_sid,
                "manager peer identity is bound to the exact interactive logon");
    bool manager_elevated = false;
    check_child(query_portable_helper_process_elevation(
                    child.dwProcessId, &manager_elevated, &error),
                "manager process elevation can be queried independently of pipe framing");
    (void)manager_elevated;  // This same-user test peer is not a UAC launch.
    check_child(server->Accept(manager, 5000, &error),
                "host authenticates the exact manager PID, image, session and logon");

    check_child(send_portable_helper_manager_start(
                    *server, grant, 701, 5000, &error),
                "host sends only the locally approved scoped grant over manager IPC");
    if (disconnect_during_start) {
        const DWORD start_entered =
            WaitForSingleObject(startup_started_event, 5000);
        server->Close();
        const DWORD child_wait = WaitForSingleObject(child.hProcess, 5000);
        DWORD child_exit_code = 1;
        const bool exit_code_read =
            GetExitCodeProcess(child.hProcess, &child_exit_code) != FALSE;
        check_child(start_entered == WAIT_OBJECT_0 &&
                        child_wait == WAIT_OBJECT_0 && exit_code_read &&
                        child_exit_code == 10,
                    "manager cleans up and exits when the host pipe closes during grant startup");
        CloseHandle(startup_started_event);
        startup_started_event = nullptr;
        CloseHandle(child.hProcess);
        child.hProcess = nullptr;
        return;
    }
    PortableHelperSecret proof{};
    const bool manager_ready = receive_portable_helper_manager_ready(
        *server, authorization, grant, 701, 5000, &proof, &error);
    const bool valid_proof = std::any_of(proof.begin(), proof.end(),
                                         [](uint8_t value) { return value != 0; });
    const bool ready_gate_open = authorization.state() ==
        PortableHelperAuthorizationState::Ready;
    SecureZeroMemory(proof.data(), proof.size());
    check_child(manager_ready && ready_gate_open && valid_proof,
                "host opens its forwarding gate only after correlated WorkerReady proof");
    PortableHelperManagerRpc manager_rpc(*server, authorization, grant);
    PortableHelperCapturedFrame frame;
    if (malformed_capture_result_mode != 0) {
        const bool accepted = manager_rpc.CaptureFrame(703, 5000, &frame, &error);
        check_child(!accepted &&
                        error.find("capture result is stale or malformed") !=
                            std::string::npos &&
                        authorization.state() ==
                            PortableHelperAuthorizationState::Revoked,
                    "a stale manager capture result fails closed and revokes forwarding");
        check_child(WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0,
                    "malformed-result manager child exits after rejecting its test response");
        DWORD malformed_exit_code = 1;
        check_child(GetExitCodeProcess(child.hProcess, &malformed_exit_code) &&
                        malformed_exit_code == 0,
                    "malformed-result child confirms its authenticated WorkerReady and response send");
        CloseHandle(child.hProcess);
        child.hProcess = nullptr;
        if (startup_started_event != nullptr) CloseHandle(startup_started_event);
        return;
    }
    check_child(manager_rpc.CaptureFrame(703, 5000, &frame, &error) &&
                    frame.width == 2 && frame.height == 2 &&
                    frame.frame_number == 17 && frame.png.size() == 8,
                "manager relays a grant-scoped captured frame through bounded PNG chunks");
    InputEvent event;
    event.kind = InputKind::Key;
    event.key.action = KeyAction::Down;
    event.key.hid_usage = 0x04;
    InputEvent pointer_event;
    pointer_event.kind = InputKind::Mouse;
    pointer_event.mouse.action = MouseAction::ButtonDown;
    pointer_event.mouse.buttons = kMouseLeft;
    check_child(!manager_rpc.SendInputEvent(705, pointer_event, 5000, &error) &&
                    authorization.state() ==
                        PortableHelperAuthorizationState::Ready,
                "manager proxy refuses an input operation outside the approved grant before IPC");
    check_child(manager_rpc.SendInputEvent(704, event, 5000, &error),
                "manager relays only the locally authorized typed input event");
    if (disconnect) {
        // This deliberately bypasses Stop: the manager must finish cleanup
        // retries on pipe loss without needing another host request.
        server->Close();
        check_child(!manager_rpc.CaptureFrame(706, 5000, &frame, &error) &&
                        authorization.state() !=
                            PortableHelperAuthorizationState::Ready,
                    "disconnected manager channel cannot forward more desktop operations");
    } else {
        check_child(manager_rpc.Stop(702, 5000, &error) &&
                        authorization.state() ==
                            PortableHelperAuthorizationState::Revoked,
                    "host waits for successful cleanup before accepting Stop ACK");
    }
    check_child(WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0,
                "manager finishes cleanup after explicit Stop or host pipe loss");
    DWORD exit_code = 1;
    check_child(GetExitCodeProcess(child.hProcess, &exit_code) &&
                    exit_code == (disconnect ? 10u : 0u),
                "manager verifies cleanup retry count and revoked state before exiting");
    CloseHandle(child.hProcess);
    child.hProcess = nullptr;
    if (startup_started_event != nullptr) CloseHandle(startup_started_event);
}

void portable_helper_manager_channel_transport() {
    exercise_portable_helper_manager_channel(false, false);
    exercise_portable_helper_manager_channel(false, false, false, 1);
    exercise_portable_helper_manager_channel(false, false, false, 2);
    exercise_portable_helper_manager_channel(false, false, false, 3);
}

void portable_helper_manager_cleanup_retries() {
    exercise_portable_helper_manager_channel(true, false);
    exercise_portable_helper_manager_channel(true, true);
    exercise_portable_helper_manager_channel(false, false, true);
}

void portable_helper_manager_process_exit_monitor() {
    using namespace chast::host;
    const std::wstring executable = executable_path();
    const std::wstring command = L"\"" + executable +
        L"\" --portable-helper-manager-exit-monitor-child";
    std::vector<wchar_t> command_line(command.begin(), command.end());
    command_line.push_back(L'\0');
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    require(CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                           nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                           &startup, &child) != FALSE,
            "manager exit monitor test starts an isolated short-lived child");
    if (child.hProcess == nullptr) return;
    CloseHandle(child.hThread);

    HANDLE observation_process = nullptr;
    const bool duplicated = DuplicateHandle(
        GetCurrentProcess(), child.hProcess, GetCurrentProcess(),
        &observation_process,
        SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0) != FALSE;
    HANDLE pending_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE exit_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    require(duplicated && pending_event != nullptr && exit_event != nullptr,
            "manager exit monitor test retains an independent observation handle");
    if (!duplicated || pending_event == nullptr || exit_event == nullptr) {
        TerminateProcess(child.hProcess, ERROR_CANCELLED);
        (void)WaitForSingleObject(child.hProcess, 5000);
        CloseHandle(child.hProcess);
        if (observation_process != nullptr) CloseHandle(observation_process);
        if (pending_event != nullptr) CloseHandle(pending_event);
        if (exit_event != nullptr) CloseHandle(exit_event);
        return;
    }

    std::mutex observation_mutex;
    std::string exit_notice;
    std::string diagnostic;
    std::string supervision_error;
    auto lifecycle = std::make_shared<PortableHelperManagerLifecycle>();
    const bool supervised = chast::host::detail::supervise_aborted_portable_helper_manager(
        &child.hProcess, true, 10,
        [&](const std::string& notice) {
          if (notice.find("manager process exit observed") != std::string::npos) {
            {
              std::lock_guard lock(observation_mutex);
              exit_notice = notice;
            }
            SetEvent(exit_event);
          } else {
            SetEvent(pending_event);
          }
        },
        &diagnostic, &supervision_error, lifecycle);
    require(supervised && child.hProcess == nullptr,
            "aborted manager supervision transfers a live process handle to the exit monitor");
    require(WaitForSingleObject(pending_event, 0) == WAIT_OBJECT_0 &&
                diagnostic.find("grant_sent=true") != std::string::npos,
            "aborted manager supervision reports that cleanup remains pending");
    { std::lock_guard lock(lifecycle->mutex);
      require(!lifecycle->process_exited && !lifecycle->stop_acknowledged,
              "transferring process ownership does not fabricate exit or helper cleanup acknowledgement"); }
    if (!supervised && child.hProcess != nullptr) {
        TerminateProcess(child.hProcess, ERROR_CANCELLED);
        (void)WaitForSingleObject(child.hProcess, 5000);
        CloseHandle(child.hProcess);
        child.hProcess = nullptr;
    }

    const DWORD child_wait = WaitForSingleObject(observation_process, 5000);
    const DWORD notice_wait = WaitForSingleObject(exit_event, 5000);
    DWORD exit_code = ERROR_GEN_FAILURE;
    const bool exit_code_read =
        GetExitCodeProcess(observation_process, &exit_code) != FALSE;
    std::string notice;
    {
      std::lock_guard lock(observation_mutex);
      notice = exit_notice;
    }
    if (child.hProcess != nullptr) CloseHandle(child.hProcess);
    CloseHandle(observation_process);
    CloseHandle(pending_event);
    CloseHandle(exit_event);
    require(child_wait == WAIT_OBJECT_0 && notice_wait == WAIT_OBJECT_0 &&
                exit_code_read && exit_code == 23 &&
                notice.find("pid=" + std::to_string(child.dwProcessId)) !=
                    std::string::npos &&
                notice.find("exit_code=23") != std::string::npos,
            "manager exit monitor reports the exact process after it exits");
    { std::lock_guard lock(lifecycle->mutex);
      require(lifecycle->process_exited && !lifecycle->stop_acknowledged,
              "process exit evidence remains distinct from correlated helper cleanup acknowledgement"); }
}

void portable_helper_elevated_manager_parent_session() {
    using namespace chast::host;
    PortableHelperProcessIdentity parent;
    std::string error;
    require(current_portable_helper_process_identity(&parent, &error) &&
                parent.session_id != 0,
            "parent-manager session test captures its interactive identity");
    bool parent_elevated = false;
    require(query_portable_helper_process_elevation(
                parent.process_id, &parent_elevated, &error),
            "parent-manager session test queries the caller token level");

    PortableHelperInstanceId instance{};
    PortableHelperConnectionId connection{};
    require(secure_random(instance.data(), instance.size()) &&
                secure_random(connection.data(), connection.size()),
            "parent-manager session test creates fresh approval scope");
    PortableHelperLocalApprovalGate gate;
    PortableHelperPendingApproval pending;
    PortableHelperLocalApprovalReceipt receipt;
    const uint32_t operations =
        static_cast<uint32_t>(PortableHelperOperation::CaptureFrames) |
        static_cast<uint32_t>(PortableHelperOperation::SendKeyboardInput);
    require(gate.QueueRemoteRequest(instance, connection, parent.session_id,
                                    operations, &pending, &error) &&
                gate.Approve(std::move(pending), operations,
                    [](const PortableHelperApprovalRequestView& request,
                       uint32_t approved, std::string*) {
                      return request.windows_session_id != 0 &&
                          request.requested_operations == approved;
                    }, &receipt, &error),
            "parent-manager test creates a one-use receipt on the local approval thread");

    const auto executable = executable_path();
    enum class ManagerTestMode { Normal, SlowCapture, FailedCleanup, DelayedExit };
    const auto make_launcher = [&](PortableHelperInstanceId instance_scope,
                                   HANDLE* retained_process,
                                   bool* canonical_arguments,
                                   const std::function<void()>& after_launch = {},
                                   ManagerTestMode mode = ManagerTestMode::Normal) {
      return PortableHelperElevatedManagerSession::Launcher(
          [&, instance_scope, retained_process, canonical_arguments,
           after_launch, mode](const std::wstring& parameters,
                         DWORD& launch_error) -> HANDLE {
        const std::wstring expected = L"--portable-helper-manager " +
            widen(hex_encode(instance_scope.data(), instance_scope.size())) + L" " +
            std::to_wstring(parent.process_id) + L" " +
            std::to_wstring(parent.creation_time);
        *canonical_arguments = parameters == expected;
        if (!*canonical_arguments) {
          launch_error = ERROR_INVALID_PARAMETER;
          return nullptr;
        }
        const wchar_t* child_mode = L"--portable-helper-manager-channel-server ";
        switch (mode) {
          case ManagerTestMode::SlowCapture:
            child_mode = L"--portable-helper-manager-channel-slow-capture-server ";
            break;
          case ManagerTestMode::FailedCleanup:
            child_mode = L"--portable-helper-manager-channel-fail-stop-server ";
            break;
          case ManagerTestMode::DelayedExit:
            child_mode = L"--portable-helper-manager-channel-delayed-exit-server ";
            break;
          case ManagerTestMode::Normal: break;
        }
        const std::wstring command = L"\"" + executable + L"\" " + child_mode +
            widen(hex_encode(instance_scope.data(), instance_scope.size())) + L" " +
            std::to_wstring(parent.process_id) + L" " +
            std::to_wstring(parent.creation_time);
        std::vector<wchar_t> command_line(command.begin(), command.end());
        command_line.push_back(L'\0');
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION child{};
        if (!CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                            nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                            nullptr, &startup, &child)) {
          launch_error = GetLastError();
          return nullptr;
        }
        CloseHandle(child.hThread);
        HANDLE retained = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), child.hProcess,
                             GetCurrentProcess(), &retained,
                             SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                             FALSE, 0)) {
          launch_error = GetLastError();
          TerminateProcess(child.hProcess, ERROR_CANCELLED);
          CloseHandle(child.hProcess);
          return nullptr;
        }
        *retained_process = retained;
        launch_error = ERROR_SUCCESS;
        if (after_launch) after_launch();
        return child.hProcess;
      });
    };
    HANDLE test_process = nullptr;
    bool canonical_manager_arguments = false;
    bool connection_live = true;
    unsigned revalidation_calls = 0;
    auto launcher = make_launcher(instance, &test_process,
                                  &canonical_manager_arguments);

    std::unique_ptr<PortableHelperElevatedManagerSession> session;
    const bool started = PortableHelperElevatedManagerSession::Start(
        std::move(receipt), 5000,
        [&](std::string* revalidation_error) {
          ++revalidation_calls;
          if (!connection_live && revalidation_error != nullptr)
            *revalidation_error = "the original viewer disconnected";
          return connection_live;
        },
        &session, &error, std::move(launcher));
    require(canonical_manager_arguments,
            "parent launcher passes only canonical instance and parent identity arguments");
    if (!parent_elevated) {
      require(!started && session == nullptr &&
                  error.find("UAC-elevated") != std::string::npos,
              "parent refuses a manager child without an elevated token before sending its grant");
      if (test_process != nullptr) {
        require(WaitForSingleObject(test_process, 5000) == WAIT_OBJECT_0,
                "rejected non-elevated manager child exits after endpoint teardown");
        CloseHandle(test_process);
      }
      return;
    }

    require(started && session != nullptr && session->ready() &&
                session->grant().instance_id == instance &&
                session->grant().connection_id == connection &&
                revalidation_calls >= 3,
            "elevated manager session consumes the approved receipt and validates WorkerReady");
    require(test_process != nullptr &&
                WaitForSingleObject(test_process, 0) == WAIT_TIMEOUT,
            "elevated manager remains alive after successful readiness");
    PortableHelperCapturedFrame frame;
    require(session->CaptureFrame(711, 5000, &frame, &error) &&
                frame.width == 2 && frame.height == 2,
            "parent manager session exposes the approved capture proxy");
    InputEvent event;
    event.kind = InputKind::Key;
    event.key.action = KeyAction::Down;
    event.key.hid_usage = 0x04;
    require(session->SendInputEvent(712, event, 5000, &error),
            "parent manager session exposes the approved typed input proxy");
    require(session->Stop(713, 5000, &error) && !session->ready(),
            "parent manager session waits for cleanup ACK and process exit");
    require(test_process != nullptr &&
                WaitForSingleObject(test_process, 5000) == WAIT_OBJECT_0,
            "manager test child exits after confirmed session cleanup");
    CloseHandle(test_process);
    test_process = nullptr;

    PortableHelperInstanceId task_instance{};
    PortableHelperConnectionId task_connection{};
    require(secure_random(task_instance.data(), task_instance.size()) &&
                secure_random(task_connection.data(), task_connection.size()),
            "background manager task test creates a new viewer scope");
    PortableHelperLocalApprovalGate task_gate;
    PortableHelperPendingApproval task_pending;
    PortableHelperLocalApprovalReceipt task_receipt;
    const uint32_t capture_only =
        static_cast<uint32_t>(PortableHelperOperation::CaptureFrames);
    require(task_gate.QueueRemoteRequest(task_instance, task_connection,
                                         parent.session_id, capture_only,
                                         &task_pending, &error) &&
                task_gate.Approve(std::move(task_pending), capture_only,
                    [](const PortableHelperApprovalRequestView& request,
                       uint32_t approved, std::string*) {
                      return request.windows_session_id != 0 &&
                          request.requested_operations == approved;
                    }, &task_receipt, &error),
            "background manager task receives a one-use local approval receipt");
    HANDLE task_process = nullptr;
    bool task_arguments_canonical = false;
    auto task_launcher = make_launcher(task_instance, &task_process,
                                      &task_arguments_canonical);
    auto manager_task = PortableHelperElevatedManagerTask::Start(
        std::move(task_receipt), 5000,
        [](std::string*) { return true; }, &error,
        std::move(task_launcher));
    require(manager_task != nullptr,
            "background manager task starts its owned UAC transaction off the caller");
    const bool task_ready = until([&] {
      const auto state = manager_task->poll();
      return state.code != ElevationCode::Pending;
    }, 10s);
    require(task_ready && manager_task->poll().code == ElevationCode::HelperReady &&
                manager_task->ready() && task_arguments_canonical,
            "background manager task reports per-connection readiness only after WorkerReady");
    PortableHelperCapturedFrame task_frame;
    require(manager_task->CaptureFrame(&task_frame, &error) &&
                task_frame.width == 2 && task_frame.height == 2,
            "background manager task forwards only its approved capture capability");
    manager_task->cancel();
    require(!manager_task->ready() && task_process != nullptr &&
                WaitForSingleObject(task_process, 5000) == WAIT_OBJECT_0,
            "background task cancellation completes helper cleanup and manager exit");
    require(until([&] { return manager_task->cleanup_status().complete(); }, 5s),
            "manager cleanup result waits for startup completion, RPC exit, Stop ACK and process exit");
    CloseHandle(task_process);

    PortableHelperInstanceId slow_instance{};
    PortableHelperConnectionId slow_connection{};
    require(secure_random(slow_instance.data(), slow_instance.size()) &&
                secure_random(slow_connection.data(), slow_connection.size()),
            "in-flight cancellation test creates a fresh approval scope");
    PortableHelperLocalApprovalGate slow_gate;
    PortableHelperPendingApproval slow_pending;
    PortableHelperLocalApprovalReceipt slow_receipt;
    require(slow_gate.QueueRemoteRequest(slow_instance, slow_connection,
                                         parent.session_id, capture_only,
                                         &slow_pending, &error) &&
                slow_gate.Approve(std::move(slow_pending), capture_only,
                    [](const PortableHelperApprovalRequestView& request,
                       uint32_t approved, std::string*) {
                      return request.windows_session_id != 0 &&
                          request.requested_operations == approved;
                    }, &slow_receipt, &error),
            "in-flight cancellation test obtains a local approval receipt");
    const std::wstring slow_event_name = L"Local\\ChastPortableHelperSlowCapture_" +
        widen(hex_encode(slow_instance.data(), slow_instance.size()));
    HANDLE slow_capture_started = CreateEventW(nullptr, TRUE, FALSE,
                                                slow_event_name.c_str());
    require(slow_capture_started != nullptr,
            "in-flight cancellation test creates a child-visible capture barrier");
    HANDLE slow_process = nullptr;
    bool slow_arguments_canonical = false;
    auto slow_launcher = make_launcher(slow_instance, &slow_process,
        &slow_arguments_canonical, {}, ManagerTestMode::SlowCapture);
    auto slow_task = PortableHelperElevatedManagerTask::Start(
        std::move(slow_receipt), 5000, [](std::string*) { return true; },
        &error, std::move(slow_launcher));
    require(slow_task != nullptr,
            "in-flight cancellation test starts its isolated manager");
    const bool slow_ready = until([&] {
      return slow_task->poll().code != ElevationCode::Pending;
    }, 10s);
    require(slow_ready && slow_task->poll().code == ElevationCode::HelperReady &&
                slow_task->ready() && slow_arguments_canonical,
            "in-flight cancellation manager reaches authenticated readiness");
    std::atomic<bool> slow_capture_succeeded{false};
    std::thread slow_capture_thread([&] {
      PortableHelperCapturedFrame slow_frame;
      std::string capture_error;
      slow_capture_succeeded = slow_task->CaptureFrame(
          &slow_frame, &capture_error);
    });
    const bool slow_rpc_entered =
        WaitForSingleObject(slow_capture_started, 5000) == WAIT_OBJECT_0;
    const auto cancel_started = std::chrono::steady_clock::now();
    slow_task->cancel();
    require(!slow_task->cleanup_status().complete() && !slow_task->cleanup_status().calls_drained,
            "in-flight helper RPC keeps cancellation cleanup explicitly pending");
    const auto cancel_elapsed = std::chrono::steady_clock::now() - cancel_started;
    DWORD slow_child_wait = slow_process != nullptr
        ? WaitForSingleObject(slow_process, 5000) : WAIT_FAILED;
    if (slow_child_wait != WAIT_OBJECT_0 && slow_process != nullptr) {
      TerminateProcess(slow_process, ERROR_CANCELLED);
      (void)WaitForSingleObject(slow_process, 5000);
    }
    slow_capture_thread.join();
    CloseHandle(slow_capture_started);
    if (slow_process != nullptr) CloseHandle(slow_process);
    require(slow_rpc_entered && cancel_elapsed < 500ms,
            "cancellation returns promptly while a helper capture RPC is in flight");
    require(slow_child_wait == WAIT_OBJECT_0 && slow_capture_succeeded.load() &&
                !slow_task->ready(),
            "background cancellation drains the capture RPC before Stop ACK and manager exit");
    require(until([&] { return slow_task->cleanup_status().complete(); }, 5s),
            "helper cleanup becomes complete only after the delayed RPC and process retire");

    PortableHelperInstanceId failed_cleanup_instance{};
    PortableHelperConnectionId failed_cleanup_connection{};
    require(secure_random(failed_cleanup_instance.data(),
                          failed_cleanup_instance.size()) &&
                secure_random(failed_cleanup_connection.data(),
                              failed_cleanup_connection.size()),
            "cleanup failure test creates a fresh approval scope");
    PortableHelperLocalApprovalGate failed_cleanup_gate;
    PortableHelperPendingApproval failed_cleanup_pending;
    PortableHelperLocalApprovalReceipt failed_cleanup_receipt;
    require(failed_cleanup_gate.QueueRemoteRequest(
                failed_cleanup_instance, failed_cleanup_connection,
                parent.session_id, capture_only, &failed_cleanup_pending, &error) &&
                failed_cleanup_gate.Approve(std::move(failed_cleanup_pending),
                    capture_only,
                    [](const PortableHelperApprovalRequestView& request,
                       uint32_t approved, std::string*) {
                      return request.windows_session_id != 0 &&
                          request.requested_operations == approved;
                    }, &failed_cleanup_receipt, &error),
            "cleanup failure test obtains a local approval receipt");
    HANDLE failed_cleanup_process = nullptr;
    bool failed_cleanup_arguments_canonical = false;
    auto failed_cleanup_launcher = make_launcher(
        failed_cleanup_instance, &failed_cleanup_process,
        &failed_cleanup_arguments_canonical, {}, ManagerTestMode::FailedCleanup);
    struct CleanupObservation {
      std::mutex mutex;
      size_t calls = 0;
      std::string error;
    };
    auto cleanup_observation = std::make_shared<CleanupObservation>();
    auto failed_cleanup_lifetime = std::make_shared<int>(0);
    const std::weak_ptr<int> retained_cleanup_lifetime = failed_cleanup_lifetime;
    auto failed_cleanup_task = PortableHelperElevatedManagerTask::Start(
        std::move(failed_cleanup_receipt), 5000,
        [failed_cleanup_lifetime](std::string*) { return true; }, &error,
        std::move(failed_cleanup_launcher),
        [cleanup_observation](const std::string& cleanup_error) {
          if (cleanup_error.find("elevated manager could not confirm helper cleanup") ==
              std::string::npos) return;
          std::lock_guard lock(cleanup_observation->mutex);
          ++cleanup_observation->calls;
          cleanup_observation->error = cleanup_error;
        });
    failed_cleanup_lifetime.reset();
    require(failed_cleanup_task != nullptr,
            "cleanup failure test starts its isolated manager");
    const bool failed_cleanup_ready = until([&] {
      return failed_cleanup_task->poll().code != ElevationCode::Pending;
    }, 10s);
    require(failed_cleanup_ready &&
                failed_cleanup_task->poll().code == ElevationCode::HelperReady &&
                failed_cleanup_task->ready() &&
                failed_cleanup_arguments_canonical,
            "cleanup failure manager reaches authenticated readiness");
    failed_cleanup_task->cancel();
    const bool cleanup_reported = until([&] {
      std::lock_guard lock(cleanup_observation->mutex);
      return cleanup_observation->calls != 0;
    }, 5s);
    const DWORD failed_cleanup_child_wait = failed_cleanup_process != nullptr
        ? WaitForSingleObject(failed_cleanup_process, 5000) : WAIT_FAILED;
    DWORD failed_cleanup_exit_code = 0;
    const bool failed_cleanup_exit_read = failed_cleanup_process != nullptr &&
        GetExitCodeProcess(failed_cleanup_process, &failed_cleanup_exit_code);
    const auto failed_cleanup_state = failed_cleanup_task->poll();
    std::string reported_cleanup_error;
    {
      std::lock_guard lock(cleanup_observation->mutex);
      reported_cleanup_error = cleanup_observation->error;
    }
    if (failed_cleanup_process != nullptr)
      CloseHandle(failed_cleanup_process);
    require(cleanup_reported &&
                reported_cleanup_error.find("elevated manager could not confirm helper cleanup") !=
                    std::string::npos,
            "cleanup observer receives the asynchronous manager cleanup failure");
    require(failed_cleanup_child_wait == WAIT_OBJECT_0 &&
                failed_cleanup_exit_read && failed_cleanup_exit_code == 10 &&
                failed_cleanup_state.code == ElevationCode::Cancelled &&
                failed_cleanup_state.reason.find("helper cleanup pending") !=
                    std::string::npos,
            "permanent cleanup failure stops after three attempts and remains observable");
    require(until([&] {
      return failed_cleanup_task->cleanup_status().process_exit_observed;
    }, 5s), "a retained ready session observes child exit after a failed Stop ACK");
    const auto failed_cleanup_result = failed_cleanup_task->cleanup_status();
    require(!failed_cleanup_result.cleanup_acknowledged &&
                !failed_cleanup_result.complete() && !failed_cleanup_result.error.empty(),
            "child exit without its cleanup ACK retains the unresolved helper obligation");
    const auto failure_reason = failed_cleanup_task->poll().reason;
    failed_cleanup_task->cancel();
    failed_cleanup_task->cancel();
    require(failed_cleanup_task->poll().reason == failure_reason,
            "repeated cancellation retains terminal cleanup evidence without growing diagnostics");
    failed_cleanup_task.reset();
    require(until([&] { return retained_cleanup_lifetime.expired(); }, 10s),
            "failed Stop releases the session and revalidator after the task is dropped");

    PortableHelperInstanceId exit_instance{};
    PortableHelperConnectionId exit_connection{};
    require(secure_random(exit_instance.data(), exit_instance.size()) &&
                secure_random(exit_connection.data(), exit_connection.size()),
            "delayed-exit manager test creates a fresh approval scope");
    PortableHelperLocalApprovalGate exit_gate;
    PortableHelperPendingApproval exit_pending;
    PortableHelperLocalApprovalReceipt exit_receipt;
    require(exit_gate.QueueRemoteRequest(exit_instance, exit_connection,
                parent.session_id, capture_only, &exit_pending, &error) &&
                exit_gate.Approve(std::move(exit_pending), capture_only,
                    [](const PortableHelperApprovalRequestView& request,
                       uint32_t approved, std::string*) {
                      return request.windows_session_id != 0 &&
                          request.requested_operations == approved;
                    }, &exit_receipt, &error),
            "delayed-exit manager test obtains local approval");
    const std::wstring exit_event_name = L"Local\\ChastPortableHelperExit_" +
        widen(hex_encode(exit_instance.data(), exit_instance.size()));
    HANDLE exit_allowed = CreateEventW(nullptr, TRUE, FALSE, exit_event_name.c_str());
    require(exit_allowed != nullptr, "manager exit is held behind a child-visible barrier");
    HANDLE exit_process = nullptr;
    bool exit_arguments_canonical = false;
    auto exit_launcher = make_launcher(exit_instance, &exit_process,
        &exit_arguments_canonical, {}, ManagerTestMode::DelayedExit);
    std::unique_ptr<PortableHelperElevatedManagerSession> exit_session;
    const bool exit_started = PortableHelperElevatedManagerSession::Start(
        std::move(exit_receipt), 5000, [](std::string*) { return true; },
        &exit_session, &error, std::move(exit_launcher));
    bool ack_only_rejected = false;
    bool second_wait_pending = false;
    if (exit_started && exit_session && exit_arguments_canonical) {
        ack_only_rejected = !exit_session->Stop(721, 500, &error) &&
            error.find("acknowledged cleanup but did not exit") != std::string::npos &&
            !exit_session->ready();
        second_wait_pending = !exit_session->Stop(722, 50, &error) &&
            error.find("acknowledged cleanup but did not exit") != std::string::npos;
    }
    SetEvent(exit_allowed);
    const bool exit_confirmed = exit_started && exit_session &&
        exit_session->Stop(723, 5000, &error);
    const DWORD exit_waited = exit_process != nullptr
        ? WaitForSingleObject(exit_process, 5000) : WAIT_FAILED;
    CloseHandle(exit_allowed);
    if (exit_process != nullptr) CloseHandle(exit_process);
    require(ack_only_rejected && second_wait_pending,
            "Stop ACK alone is not success and repeated waits keep the gate closed");
    require(exit_confirmed && exit_waited == WAIT_OBJECT_0,
            "a later Stop confirms exit without replaying cleanup after its ACK");

    PortableHelperInstanceId abandoned_instance{};
    PortableHelperConnectionId abandoned_connection{};
    require(secure_random(abandoned_instance.data(), abandoned_instance.size()) &&
                secure_random(abandoned_connection.data(),
                              abandoned_connection.size()),
            "destructor monitor test creates a fresh approval scope");
    PortableHelperLocalApprovalGate abandoned_gate;
    PortableHelperPendingApproval abandoned_pending;
    PortableHelperLocalApprovalReceipt abandoned_receipt;
    require(abandoned_gate.QueueRemoteRequest(
                abandoned_instance, abandoned_connection, parent.session_id,
                capture_only, &abandoned_pending, &error) &&
                abandoned_gate.Approve(std::move(abandoned_pending), capture_only,
                    [](const PortableHelperApprovalRequestView& request,
                       uint32_t approved, std::string*) {
                      return request.windows_session_id != 0 &&
                          request.requested_operations == approved;
                    }, &abandoned_receipt, &error),
            "destructor monitor test obtains a local approval receipt");
    const std::wstring abandoned_exit_event_name =
        L"Local\\ChastPortableHelperExit_" +
        widen(hex_encode(abandoned_instance.data(), abandoned_instance.size()));
    HANDLE abandoned_exit_allowed = CreateEventW(
        nullptr, TRUE, FALSE, abandoned_exit_event_name.c_str());
    HANDLE abandoned_exit_observed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    require(abandoned_exit_allowed != nullptr && abandoned_exit_observed != nullptr,
            "destructor monitor test creates manager exit barriers");
    if (abandoned_exit_allowed == nullptr || abandoned_exit_observed == nullptr) {
      if (abandoned_exit_allowed != nullptr) CloseHandle(abandoned_exit_allowed);
      if (abandoned_exit_observed != nullptr) CloseHandle(abandoned_exit_observed);
      return;
    }
    HANDLE abandoned_process = nullptr;
    bool abandoned_arguments_canonical = false;
    auto abandoned_launcher = make_launcher(
        abandoned_instance, &abandoned_process,
        &abandoned_arguments_canonical, {}, ManagerTestMode::DelayedExit);
    std::string abandoned_exit_notice;
    std::mutex abandoned_notice_mutex;
    std::unique_ptr<PortableHelperElevatedManagerSession> abandoned_session;
    const bool abandoned_started = PortableHelperElevatedManagerSession::Start(
        std::move(abandoned_receipt), 5000, [](std::string*) { return true; },
        &abandoned_session, &error, std::move(abandoned_launcher),
        [&](const std::string& notice) {
          if (notice.find("manager process exit observed") == std::string::npos)
            return;
          {
            std::lock_guard lock(abandoned_notice_mutex);
            abandoned_exit_notice = notice;
          }
          SetEvent(abandoned_exit_observed);
        });
    const bool abandoned_ack_then_timeout = abandoned_started &&
        abandoned_session && abandoned_arguments_canonical &&
        !abandoned_session->Stop(731, 100, &error) &&
        error.find("acknowledged cleanup but did not exit") != std::string::npos;
    abandoned_session.reset();
    SetEvent(abandoned_exit_allowed);
    const DWORD abandoned_process_wait = abandoned_process != nullptr
        ? WaitForSingleObject(abandoned_process, 5000) : WAIT_FAILED;
    const DWORD abandoned_notice_wait = WaitForSingleObject(
        abandoned_exit_observed, 5000);
    std::string final_abandoned_notice;
    {
      std::lock_guard lock(abandoned_notice_mutex);
      final_abandoned_notice = abandoned_exit_notice;
    }
    if (abandoned_process != nullptr) CloseHandle(abandoned_process);
    CloseHandle(abandoned_exit_allowed);
    CloseHandle(abandoned_exit_observed);
    require(abandoned_ack_then_timeout &&
                abandoned_process_wait == WAIT_OBJECT_0 &&
                abandoned_notice_wait == WAIT_OBJECT_0 &&
                final_abandoned_notice.find("exit_code=0") != std::string::npos,
            "session destruction transfers an ACKed but still-live manager to exit monitoring");

    PortableHelperInstanceId cancelled_instance{};
    PortableHelperConnectionId cancelled_connection{};
    require(secure_random(cancelled_instance.data(), cancelled_instance.size()) &&
                secure_random(cancelled_connection.data(), cancelled_connection.size()),
            "startup-cancellation test creates an isolated approval scope");
    PortableHelperLocalApprovalGate cancelled_gate;
    PortableHelperPendingApproval cancelled_pending;
    PortableHelperLocalApprovalReceipt cancelled_receipt;
    require(cancelled_gate.QueueRemoteRequest(
                cancelled_instance, cancelled_connection, parent.session_id,
                capture_only, &cancelled_pending, &error) &&
                cancelled_gate.Approve(std::move(cancelled_pending), capture_only,
                    [](const PortableHelperApprovalRequestView& request,
                       uint32_t approved, std::string*) {
                      return request.windows_session_id != 0 &&
                          request.requested_operations == approved;
                    }, &cancelled_receipt, &error),
            "startup-cancellation test obtains a local receipt");
    bool cancelled_arguments_canonical = false;
    HANDLE cancelled_process = nullptr;
    bool cancelled_connection_live = true;
    std::mutex cancelled_launch_mutex;
    std::condition_variable cancelled_launch_changed;
    bool cancelled_launcher_entered = false;
    bool allow_cancelled_launcher_return = false;
    auto cancelled_launcher = make_launcher(
        cancelled_instance, &cancelled_process, &cancelled_arguments_canonical,
        [&] {
          std::unique_lock lock(cancelled_launch_mutex);
          cancelled_launcher_entered = true;
          cancelled_launch_changed.notify_all();
          cancelled_launch_changed.wait(lock, [&] {
            return allow_cancelled_launcher_return;
          });
        });
    auto cancelled_task = PortableHelperElevatedManagerTask::Start(
        std::move(cancelled_receipt), 5000,
        [&](std::string*) { return cancelled_connection_live; }, &error,
        std::move(cancelled_launcher));
    require(cancelled_task != nullptr,
            "startup cancellation task launches through the isolated manager fixture");
    bool launch_window_observed = false;
    {
      std::unique_lock lock(cancelled_launch_mutex);
      launch_window_observed = cancelled_launch_changed.wait_for(
          lock, 5s, [&] { return cancelled_launcher_entered; });
    }
    cancelled_connection_live = false;
    cancelled_task->cancel();
    const bool cancellation_visible_before_launcher_return =
        launch_window_observed &&
        cancelled_task->poll().code == ElevationCode::Cancelled;
    require(!cancelled_task->cleanup_status().complete() && !cancelled_task->cleanup_status().startup_finished,
            "a cancelled UAC launch that has not returned cannot be reported cleaned up");
    {
      std::lock_guard lock(cancelled_launch_mutex);
      allow_cancelled_launcher_return = true;
    }
    cancelled_launch_changed.notify_all();
    require(launch_window_observed && cancelled_arguments_canonical,
            "startup cancellation test observes the manager launch window");
    require(until([&] {
              return cancelled_task->poll().code != ElevationCode::Pending;
            }, 10s) && cancelled_task->poll().code == ElevationCode::Cancelled &&
                cancellation_visible_before_launcher_return &&
                cancelled_process != nullptr &&
                WaitForSingleObject(cancelled_process, 5000) == WAIT_OBJECT_0,
            "viewer cancellation is immediately observable during UAC startup, prevents grant delivery and tears down the child");
    CloseHandle(cancelled_process);

    PortableHelperInstanceId disconnected_instance{};
    PortableHelperConnectionId disconnected_connection{};
    require(secure_random(disconnected_instance.data(), disconnected_instance.size()) &&
                secure_random(disconnected_connection.data(), disconnected_connection.size()),
            "post-ready disconnect test creates a fresh approval scope");
    PortableHelperLocalApprovalGate disconnected_gate;
    PortableHelperPendingApproval disconnected_pending;
    PortableHelperLocalApprovalReceipt disconnected_receipt;
    require(disconnected_gate.QueueRemoteRequest(
                disconnected_instance, disconnected_connection,
                parent.session_id, operations, &disconnected_pending, &error) &&
                disconnected_gate.Approve(std::move(disconnected_pending), operations,
                    [](const PortableHelperApprovalRequestView& request,
                       uint32_t approved, std::string*) {
                      return request.windows_session_id != 0 &&
                          request.requested_operations == approved;
                    }, &disconnected_receipt, &error),
            "post-ready disconnect test obtains a separately approved receipt");
    bool disconnected_connection_live = true;
    bool disconnected_arguments_canonical = false;
    HANDLE disconnected_process = nullptr;
    auto disconnected_launcher = make_launcher(
        disconnected_instance, &disconnected_process,
        &disconnected_arguments_canonical);
    std::unique_ptr<PortableHelperElevatedManagerSession> disconnected_session;
    const bool disconnected_started = PortableHelperElevatedManagerSession::Start(
        std::move(disconnected_receipt), 5000,
        [&](std::string* revalidation_error) {
          if (!disconnected_connection_live && revalidation_error != nullptr)
            *revalidation_error = "the original viewer disconnected";
          return disconnected_connection_live;
        },
        &disconnected_session, &error, std::move(disconnected_launcher));
    require(disconnected_arguments_canonical && disconnected_started &&
                disconnected_session != nullptr && disconnected_session->ready(),
            "post-ready disconnect test starts an authenticated manager session");
    disconnected_connection_live = false;
    PortableHelperCapturedFrame stale_frame;
    require(!disconnected_session->CaptureFrame(714, 5000, &stale_frame, &error) &&
                error.find("viewer disconnected") != std::string::npos &&
                !disconnected_session->ready(),
            "a disconnected original viewer cannot use capture and closes the manager gate");
    require(disconnected_process != nullptr &&
                WaitForSingleObject(disconnected_process, 5000) == WAIT_OBJECT_0,
            "post-ready viewer loss waits for manager cleanup and process exit");
    DWORD disconnected_exit_code = 1;
    const bool disconnected_exit_read =
        GetExitCodeProcess(disconnected_process, &disconnected_exit_code) != FALSE;
    require(disconnected_exit_read && disconnected_exit_code == ERROR_SUCCESS,
            "post-ready disconnect cleanup is acknowledged by the manager");
    CloseHandle(disconnected_process);

    PortableHelperInstanceId stale_instance{};
    PortableHelperConnectionId stale_connection{};
    require(secure_random(stale_instance.data(), stale_instance.size()) &&
                secure_random(stale_connection.data(), stale_connection.size()),
            "stale-manager test creates a second isolated approval scope");
    PortableHelperLocalApprovalGate stale_gate;
    PortableHelperPendingApproval stale_pending;
    PortableHelperLocalApprovalReceipt stale_receipt;
    require(stale_gate.QueueRemoteRequest(stale_instance, stale_connection,
                                          parent.session_id, operations,
                                          &stale_pending, &error) &&
                stale_gate.Approve(std::move(stale_pending), operations,
                    [](const PortableHelperApprovalRequestView& request,
                       uint32_t approved, std::string*) {
                      return request.windows_session_id != 0 &&
                          request.requested_operations == approved;
                    }, &stale_receipt, &error),
            "stale-manager test obtains a separately approved one-use receipt");
    bool stale_connection_live = true;
    bool stale_arguments_canonical = false;
    HANDLE stale_process = nullptr;
    auto stale_launcher = make_launcher(stale_instance, &stale_process,
        &stale_arguments_canonical, [&] { stale_connection_live = false; });
    std::unique_ptr<PortableHelperElevatedManagerSession> stale_session;
    const bool stale_started = PortableHelperElevatedManagerSession::Start(
        std::move(stale_receipt), 5000,
        [&](std::string* revalidation_error) {
          if (!stale_connection_live && revalidation_error != nullptr)
            *revalidation_error = "the viewer disconnected while UAC was pending";
          return stale_connection_live;
        },
        &stale_session, &error, std::move(stale_launcher));
    require(stale_arguments_canonical && !stale_started &&
                stale_session == nullptr &&
                error.find("viewer disconnected") != std::string::npos,
            "parent revalidates the original viewer after UAC launch and before grant delivery");
    require(stale_process != nullptr &&
                WaitForSingleObject(stale_process, 5000) == WAIT_OBJECT_0,
            "stale viewer cancellation closes the manager before it can own a grant");
    CloseHandle(stale_process);
}

void portable_helper_parent_rpc_rejection_revokes_gate() {
    using namespace chast::host;
    PortableHelperProcessIdentity parent;
    std::string error;
    require(current_portable_helper_process_identity(&parent, &error) &&
                parent.session_id != 0,
            "parent-RPC rejection test captures its interactive parent identity");
    PortableHelperInstanceId instance{};
    PortableHelperConnectionId connection_id{};
    require(secure_random(instance.data(), instance.size()) &&
                secure_random(connection_id.data(), connection_id.size()),
            "parent-RPC rejection test creates unique helper and connection scopes");

    const auto executable = executable_path();
    const std::wstring command = L"\"" + executable +
        L"\" --portable-helper-negative-input-control-server " +
        widen(hex_encode(instance.data(), instance.size())) + L" " +
        std::to_wstring(parent.process_id) + L" " +
        std::to_wstring(parent.creation_time);
    std::vector<wchar_t> command_line(command.begin(), command.end());
    command_line.push_back(L'\0');
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    require(CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                           nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                           &startup, &child) != FALSE,
            "launch a test helper that returns a negative correlated input ACK");
    CloseHandle(child.hThread);
    const auto stop_child = [&] {
        if (WaitForSingleObject(child.hProcess, 0) != WAIT_OBJECT_0)
            (void)TerminateProcess(child.hProcess, ERROR_CANCELLED);
        (void)WaitForSingleObject(child.hProcess, 5000);
    };
    const auto check_child = [&](bool condition, const char* message) {
        if (condition) return;
        stop_child();
        CloseHandle(child.hProcess);
        child.hProcess = nullptr;
        require(false, message);
    };

    PortableHelperProcessIdentity helper_identity;
    check_child(query_portable_helper_process_identity(
                    child.dwProcessId, &helper_identity, &error),
                "parent-RPC rejection test queries the helper process identity");
    auto pipe = PortableHelperPipe::ConnectClient(instance, helper_identity,
                                                   5000, &error);
    check_child(pipe != nullptr,
                "parent-RPC rejection test authenticates its helper pipe peer");

    PortableHelperAuthorization authorization;
    PortableHelperGrant grant;
    const uint32_t operations = static_cast<uint32_t>(
        PortableHelperOperation::SendKeyboardInput);
    PortableHelperSecret proof{};
    check_child(begin_local_approval_test_grant(
                    authorization, instance, connection_id,
                    parent.session_id, operations, &grant, &error) &&
                    make_portable_helper_worker_ready_proof(
                        grant, &proof, &error) &&
                    authorization.ConfirmBrokerManagedWorkerReady(
                        grant, proof, &error),
                "parent-RPC rejection test establishes a locally approved ready grant");
    SecureZeroMemory(proof.data(), proof.size());

    PortableHelperServiceConnection service_connection;
    service_connection.instance_id = instance;
    service_connection.channel = std::move(pipe);
    InputEvent event;
    event.kind = InputKind::Key;
    event.key.action = KeyAction::Down;
    event.key.hid_usage = 0x04;
    std::string rpc_error;
    const bool accepted = request_portable_helper_input_event(
        service_connection, authorization, grant, 301, event, 5000,
        &rpc_error);
    check_child(!accepted && service_connection.channel == nullptr &&
                    authorization.state() ==
                        PortableHelperAuthorizationState::Revoked,
                "a negative correlated input ACK closes the pipe and revokes the parent forwarding gate");
    check_child(WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0,
                "the isolated helper observes parent-channel closure after a rejected RPC");
    DWORD exit_code = 1;
    check_child(GetExitCodeProcess(child.hProcess, &exit_code) && exit_code == 7,
                "helper exits through its failed-control-channel cleanup path");
    CloseHandle(child.hProcess);
    child.hProcess = nullptr;
}

void portable_helper_service_session_worker_control_loop() {
    using namespace chast::host;
    PortableHelperProcessIdentity parent;
    std::string error;
    require(current_portable_helper_process_identity(&parent, &error) &&
                parent.session_id != 0,
            "worker-control integration test captures its interactive parent identity");
    PortableHelperInstanceId instance{};
    PortableHelperConnectionId connection{};
    require(secure_random(instance.data(), instance.size()) &&
                secure_random(connection.data(), connection.size()),
            "worker-control integration test creates unique service and connection scopes");

    const auto executable = executable_path();
    const std::wstring command = L"\"" + executable +
        L"\" --portable-helper-worker-control-server " +
        widen(hex_encode(instance.data(), instance.size())) + L" " +
        std::to_wstring(parent.process_id) + L" " +
        std::to_wstring(parent.creation_time);
    std::vector<wchar_t> command_line(command.begin(), command.end());
    command_line.push_back(L'\0');
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    require(CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                           nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                           &startup, &child) != FALSE,
            "launch an isolated helper with the session-worker control loop");
    CloseHandle(child.hThread);
    const auto stop_child = [&] {
        if (child.hProcess == nullptr) return;
        if (WaitForSingleObject(child.hProcess, 0) != WAIT_OBJECT_0)
            (void)TerminateProcess(child.hProcess, ERROR_CANCELLED);
        (void)WaitForSingleObject(child.hProcess, 5000);
    };
    const auto check_child = [&](bool condition, const char* message) {
        if (condition) return;
        stop_child();
        if (child.hProcess != nullptr) CloseHandle(child.hProcess);
        child.hProcess = nullptr;
        require(false, message);
    };

    PortableHelperProcessIdentity helper_identity;
    check_child(query_portable_helper_process_identity(
                    child.dwProcessId, &helper_identity, &error),
                "worker-control integration test queries the helper identity");
    auto control = PortableHelperPipe::ConnectClient(
        instance, helper_identity, 5000, &error);
    check_child(control != nullptr,
                "parent connects only to the exact worker-control helper");

    constexpr uint32_t operations =
        static_cast<uint32_t>(PortableHelperOperation::CaptureFrames) |
        static_cast<uint32_t>(PortableHelperOperation::SendKeyboardInput);
    PortableHelperAuthorization parent_authorization;
    PortableHelperGrant parent_grant;
    require(begin_local_approval_test_grant(
                parent_authorization, instance, connection,
                parent.session_id, operations, &parent_grant, &error),
            "parent creates a capability only after simulated local approval");

    PortableHelperGrant wrong_session_grant = parent_grant;
    ++wrong_session_grant.windows_session_id;
    PortableHelperMessage start;
    require(make_portable_helper_session_worker_start_request(
                wrong_session_grant, 200, &start, &error) &&
                control->Send(std::move(start), 5000, &error),
            "parent sends a malformed-scope worker start for negative coverage");
    PortableHelperMessage response;
    check_child(control->Receive(&response, 5000, &error) &&
                    response.type == PortableHelperMessageType::Acknowledgement &&
                    response.request_id == 200 &&
                    response.payload == std::vector<uint8_t>{0},
                "helper rejects a grant targeting another Windows session");

    PortableHelperServiceConnection service_connection;
    service_connection.instance_id = instance;
    service_connection.channel = std::move(control);
    PortableHelperPipe& control_pipe = *service_connection.channel;
    check_child(start_portable_helper_session_worker(
                    service_connection, parent_authorization, parent_grant,
                    10000, &error) &&
                    parent_authorization.state() ==
                        PortableHelperAuthorizationState::Ready,
                "parent caller starts the worker and opens its request gate only after correlated ACK and WorkerReady proof");

    PortableHelperCapturedFrame frame;
    check_child(request_portable_helper_capture_frame(
                    service_connection, parent_authorization, parent_grant,
                    202, 5000, &frame, &error) &&
                    frame.width == 2 && frame.height == 2 &&
                    frame.frame_number == 23 && !frame.png.empty(),
                "parent RPC atomically receives only the worker's grant-bound captured PNG chunks");
    if (!frame.png.empty())
        SecureZeroMemory(frame.png.data(), frame.png.size());

    PortableHelperCapturedFrame concurrent_frame_a;
    PortableHelperCapturedFrame concurrent_frame_b;
    auto capture_a = std::async(std::launch::async, [&] {
        std::string request_error;
        return request_portable_helper_capture_frame(
            service_connection, parent_authorization, parent_grant, 208,
            5000, &concurrent_frame_a, &request_error);
    });
    auto capture_b = std::async(std::launch::async, [&] {
        std::string request_error;
        return request_portable_helper_capture_frame(
            service_connection, parent_authorization, parent_grant, 209,
            5000, &concurrent_frame_b, &request_error);
    });
    check_child(capture_a.get() && capture_b.get() &&
                    concurrent_frame_a.width == 2 &&
                    concurrent_frame_b.width == 2 &&
                    !concurrent_frame_a.png.empty() &&
                    !concurrent_frame_b.png.empty(),
                "concurrent parent capture callers serialize complete request/response pairs without cross-correlating frames");
    SecureZeroMemory(concurrent_frame_a.png.data(),
                     concurrent_frame_a.png.size());
    SecureZeroMemory(concurrent_frame_b.png.data(),
                     concurrent_frame_b.png.size());

    InputEvent key;
    key.kind = InputKind::Key;
    key.key.action = KeyAction::Down;
    key.key.hid_usage = 0x04;
    check_child(request_portable_helper_input_event(
                    service_connection, parent_authorization, parent_grant,
                    203, key, 5000, &error),
                "parent RPC waits for the worker's correlated typed input completion acknowledgement");

    check_child(stop_portable_helper_session_worker(
                    service_connection, parent_authorization, parent_grant,
                    10000, &error) &&
                    parent_authorization.state() ==
                        PortableHelperAuthorizationState::Revoked,
                "parent caller revokes its forwarding gate after helper confirms worker exit");

    PortableHelperConnectionId second_connection{};
    require(secure_random(second_connection.data(), second_connection.size()),
            "single-use worker test creates a fresh connection generation");
    PortableHelperAuthorization second_authorization;
    PortableHelperGrant second_grant;
    require(begin_local_approval_test_grant(
                second_authorization, instance, second_connection,
                parent.session_id, operations, &second_grant, &error) &&
                make_portable_helper_session_worker_start_request(
                    second_grant, 207, &start, &error) &&
                control_pipe.Send(std::move(start), 5000, &error),
            "parent tries to reuse the UAC-approved helper for a second connection");
    check_child(control_pipe.Receive(&response, 5000, &error) &&
                    response.type == PortableHelperMessageType::Acknowledgement &&
                    response.request_id == 207 &&
                    response.payload == std::vector<uint8_t>{0},
                "one helper authorization cannot be replayed to start another session worker");

    PortableHelperMessage status;
    status.type = PortableHelperMessageType::Status;
    status.request_id = 205;
    require(control_pipe.Send(std::move(status), 5000, &error),
            "helper remains available for cleanup after its worker stops");
    check_child(control_pipe.Receive(&response, 5000, &error) &&
                    response.type == PortableHelperMessageType::Acknowledgement &&
                    response.request_id == 205 &&
                    response.payload == std::vector<uint8_t>{1},
                "helper reports control readiness after per-connection cleanup");

    PortableHelperMessage stop_service;
    stop_service.type = PortableHelperMessageType::Stop;
    stop_service.request_id = 206;
    require(control_pipe.Send(std::move(stop_service), 5000, &error),
            "parent stops the now-idle helper service");
    check_child(control_pipe.Receive(&response, 5000, &error) &&
                    response.type == PortableHelperMessageType::Acknowledgement &&
                    response.request_id == 206 &&
                    response.payload == std::vector<uint8_t>{1},
                "helper acknowledges service stop after worker cleanup");
    service_connection.Reset();
    check_child(WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0,
                "worker-control helper exits after clean session-worker shutdown");
    DWORD exit_code = 1;
    check_child(GetExitCodeProcess(child.hProcess, &exit_code) && exit_code == 0,
                "worker-control helper child exits successfully");
    CloseHandle(child.hProcess);
    child.hProcess = nullptr;
}

void portable_helper_service_retries_failed_input_cleanup() {
    using namespace chast::host;
    PortableHelperProcessIdentity parent;
    std::string error;
    require(current_portable_helper_process_identity(&parent, &error) &&
                parent.session_id != 0,
            "cleanup retry test captures the interactive parent identity");
    PortableHelperInstanceId instance{};
    PortableHelperConnectionId connection{};
    require(secure_random(instance.data(), instance.size()) &&
                secure_random(connection.data(), connection.size()),
            "cleanup retry test creates an isolated connection generation");

    const auto executable = executable_path();
    const std::wstring command = L"\"" + executable +
        L"\" --portable-helper-worker-retry-cleanup-control-server " +
        widen(hex_encode(instance.data(), instance.size())) + L" " +
        std::to_wstring(parent.process_id) + L" " +
        std::to_wstring(parent.creation_time);
    std::vector<wchar_t> command_line(command.begin(), command.end());
    command_line.push_back(L'\0');
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    require(CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                           nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                           &startup, &child) != FALSE,
            "launch a helper whose first emergency cleanup attempt fails");
    CloseHandle(child.hThread);
    const auto stop_child = [&] {
        if (WaitForSingleObject(child.hProcess, 0) != WAIT_OBJECT_0)
            (void)TerminateProcess(child.hProcess, ERROR_CANCELLED);
        (void)WaitForSingleObject(child.hProcess, 5000);
        CloseHandle(child.hProcess);
    };
    const auto check = [&](bool condition, const char* description) {
        if (condition) return;
        stop_child();
        require(false, description);
    };

    PortableHelperProcessIdentity helper;
    check(query_portable_helper_process_identity(child.dwProcessId, &helper,
                                                  &error),
          "query the cleanup-retry helper identity");
    auto control = PortableHelperPipe::ConnectClient(
        instance, helper, 5000, &error);
    check(control != nullptr, "connect to the cleanup-retry helper");

    PortableHelperAuthorization authorization;
    PortableHelperGrant grant;
    const uint32_t operations =
        static_cast<uint32_t>(PortableHelperOperation::CaptureFrames) |
        static_cast<uint32_t>(PortableHelperOperation::SendKeyboardInput);
    check(begin_local_approval_test_grant(
              authorization, instance, connection, parent.session_id,
              operations, &grant, &error),
          "create the test-only authorized keyboard grant");
    PortableHelperServiceConnection service_connection;
    service_connection.instance_id = instance;
    service_connection.channel = std::move(control);
    const bool worker_started = start_portable_helper_session_worker(
        service_connection, authorization, grant, 10000, &error);
    if (!worker_started)
        std::fprintf(stderr, "cleanup retry worker start error: %s\n",
                     error.c_str());
    check(worker_started,
          "start the isolated session worker before testing cleanup retry");

    PortableHelperMessage stop_worker;
    stop_worker.type = PortableHelperMessageType::SessionWorkerStop;
    stop_worker.request_id = 402;
    stop_worker.payload.insert(stop_worker.payload.end(),
                               connection.begin(), connection.end());
    for (unsigned shift = 0; shift < 64; shift += 8)
        stop_worker.payload.push_back(
            static_cast<uint8_t>(grant.generation >> shift));
    check(service_connection.channel->Send(std::move(stop_worker), 5000,
                                            &error),
          "request worker shutdown so the injected cleanup failure is reached");
    PortableHelperMessage response;
    check(service_connection.channel->Receive(&response, 10000, &error) &&
              response.type == PortableHelperMessageType::Acknowledgement &&
              response.request_id == 402 &&
              response.payload == std::vector<uint8_t>{0},
          "helper reports the first cleanup failure without claiming release");
    check(authorization.Revoke([] { return true; }, [] { return true; },
                               &error),
          "parent closes its local grant gate after the failed cleanup result");

    PortableHelperMessage stop_service;
    stop_service.type = PortableHelperMessageType::Stop;
    stop_service.request_id = 403;
    check(service_connection.channel->Send(std::move(stop_service), 5000,
                                            &error) &&
              service_connection.channel->Receive(&response, 10000, &error) &&
              response.type == PortableHelperMessageType::Acknowledgement &&
              response.request_id == 403 &&
              response.payload == std::vector<uint8_t>{1},
          "service shutdown retries pending input cleanup before acknowledging Stop");
    service_connection.Reset();
    check(WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0,
          "helper exits after the retry confirms cleanup");
    DWORD exit_code = 1;
    check(GetExitCodeProcess(child.hProcess, &exit_code) && exit_code == 0,
          "cleanup retry helper records exactly one failed and one successful attempt");
    CloseHandle(child.hProcess);
    child.hProcess = nullptr;
}

void portable_helper_service_requires_emergency_input_release(
    bool cleanup_provider_only = false) {
    using namespace chast::host;
    PortableHelperProcessIdentity parent;
    std::string error;
    require(current_portable_helper_process_identity(&parent, &error) &&
                parent.session_id != 0,
            "input-release policy test captures the interactive parent identity");
    PortableHelperInstanceId instance{};
    PortableHelperConnectionId connection{};
    require(secure_random(instance.data(), instance.size()) &&
                secure_random(connection.data(), connection.size()),
            "input-release policy test creates isolated scope identifiers");
    const auto executable = executable_path();
    const std::wstring command = L"\"" + executable + L"\" " +
        (cleanup_provider_only
             ? L"--portable-helper-worker-unvalidated-input-control-server "
             : L"--portable-helper-worker-no-release-control-server ") +
        widen(hex_encode(instance.data(), instance.size())) + L" " +
        std::to_wstring(parent.process_id) + L" " +
        std::to_wstring(parent.creation_time);
    std::vector<wchar_t> command_line(command.begin(), command.end());
    command_line.push_back(L'\0');
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    require(CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                           nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                           &startup, &child) != FALSE,
            cleanup_provider_only
                ? "launch a helper with a cleanup callback but no physical-key conflict policy"
                : "launch a helper without an emergency input-release provider");
    CloseHandle(child.hThread);
    auto cleanup_child = [&] {
        if (WaitForSingleObject(child.hProcess, 0) != WAIT_OBJECT_0)
            (void)TerminateProcess(child.hProcess, ERROR_CANCELLED);
        (void)WaitForSingleObject(child.hProcess, 5000);
        CloseHandle(child.hProcess);
    };

    PortableHelperProcessIdentity helper_identity;
    if (!query_portable_helper_process_identity(child.dwProcessId,
                                               &helper_identity, &error)) {
        cleanup_child();
        require(false, "query the helper missing its input-release provider");
    }
    auto control = PortableHelperPipe::ConnectClient(
        instance, helper_identity, 5000, &error);
    if (!control) {
        cleanup_child();
        require(false, "connect to the helper input-release policy test");
    }

    PortableHelperAuthorization authorization;
    PortableHelperGrant grant;
    const uint32_t input_operation = static_cast<uint32_t>(
        PortableHelperOperation::SendKeyboardInput);
    require(begin_local_approval_test_grant(
                authorization, instance, connection, parent.session_id,
                input_operation, &grant, &error),
            "create a locally authorized keyboard grant for policy rejection");
    PortableHelperMessage start;
    require(make_portable_helper_session_worker_start_request(
                grant, 301, &start, &error) &&
                control->Send(std::move(start), 5000, &error),
            "request a keyboard worker without an emergency cleanup provider");
    PortableHelperMessage response;
    const bool received = control->Receive(&response, 5000, &error);
    if (!received || response.type != PortableHelperMessageType::Acknowledgement ||
        response.request_id != 301 ||
        response.payload != std::vector<uint8_t>{0} ||
        authorization.state() !=
            PortableHelperAuthorizationState::AwaitingWorkerReady) {
        std::fprintf(stderr,
                     "input-release refusal: received=%d type=%u id=%llu "
                     "payload-size=%zu payload=%u auth-state=%u error=%s\n",
                     received ? 1 : 0, static_cast<unsigned>(response.type),
                     static_cast<unsigned long long>(response.request_id),
                     response.payload.size(),
                     response.payload.empty() ? 255u : response.payload[0],
                     static_cast<unsigned>(authorization.state()), error.c_str());
    }
    const bool rejected = received &&
        response.type == PortableHelperMessageType::Acknowledgement &&
        response.request_id == 301 &&
        response.payload == std::vector<uint8_t>{0} &&
        authorization.state() == PortableHelperAuthorizationState::AwaitingWorkerReady;
    require(authorization.Revoke([] { return true; }, [] { return true; },
                                 &error),
            "parent revokes its pending grant after helper rejects unsafe input startup");
    require(rejected,
            "helper refuses input capability until emergency cleanup and physical-key conflict policy are validated");

    PortableHelperMessage stop;
    stop.type = PortableHelperMessageType::Stop;
    stop.request_id = 302;
    require(control->Send(std::move(stop), 5000, &error) &&
                control->Receive(&response, 5000, &error) &&
                response.type == PortableHelperMessageType::Acknowledgement &&
                response.request_id == 302 &&
                response.payload == std::vector<uint8_t>{1},
            "a rejected input grant leaves the helper available for safe shutdown");
    control.reset();
    require(WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0,
            "input-release policy helper exits after clean Stop");
    DWORD exit_code = 1;
    require(GetExitCodeProcess(child.hProcess, &exit_code) && exit_code == 0,
            "input-release policy helper returns success");
    CloseHandle(child.hProcess);
}

void portable_helper_session_worker_pipe() {
    using namespace chast::host;
    PortableHelperProcessIdentity broker;
    std::wstring logon_sid;
    std::string error;
    require(current_portable_helper_process_identity(&broker, &error) &&
                broker.session_id != 0 &&
                current_portable_helper_logon_sid(&logon_sid, &error) &&
                logon_sid == broker.logon_sid,
            "worker endpoint test captures its interactive broker identity");

    PortableHelperInstanceId instance{}, connection{};
    require(secure_random(instance.data(), instance.size()) &&
                secure_random(connection.data(), connection.size()),
            "worker endpoint test generates independent instance and session IDs");
    PortableHelperInstanceId zero_connection{};
    require(PortableHelperPipe::SessionWorkerEndpointName(
                instance, zero_connection).empty(),
            "worker endpoint derivation rejects an empty connection scope");
    require(PortableHelperPipe::InputCleanupEndpointName(
                instance, connection, 0).empty(),
            "cleanup endpoint derivation rejects an empty generation");
    const std::wstring control_name = PortableHelperPipe::EndpointName(instance);
    const std::wstring worker_name =
        PortableHelperPipe::SessionWorkerEndpointName(instance, connection);
    const std::wstring cleanup_name =
        PortableHelperPipe::InputCleanupEndpointName(instance, connection, 35);
    require(!control_name.empty() && !worker_name.empty() &&
                !cleanup_name.empty() && control_name != worker_name &&
                cleanup_name != worker_name && cleanup_name != control_name &&
                cleanup_name.find(L"-g0000000000000023") != std::wstring::npos &&
                worker_name.find(widen(hex_encode(connection.data(),
                                                  connection.size()))) !=
                    std::wstring::npos,
            "session worker and cleanup endpoints are separate and cleanup is generation-scoped");

    auto control = PortableHelperPipe::CreateServer(instance, logon_sid, &error);
    require(control != nullptr,
            "create the existing per-instance broker control endpoint");
    auto worker = PortableHelperPipe::CreateSessionWorkerServer(
        instance, connection, logon_sid, &error);
    require(worker != nullptr,
            "create a separate authenticated endpoint for one session worker");
    auto cleanup_endpoint = PortableHelperPipe::CreateInputCleanupServer(
        instance, connection, 35, logon_sid, &error);
    require(cleanup_endpoint != nullptr,
            "create a separate cleanup-worker endpoint bound to one generation");
    PortableHelperInstanceId wrong_connection{};
    require(secure_random(wrong_connection.data(), wrong_connection.size()),
            "generate a distinct connection scope for a negative endpoint probe");
    require(!PortableHelperPipe::ConnectSessionWorkerClient(
                instance, wrong_connection, broker, 0, &error),
            "a different connection scope cannot attach to this worker endpoint");
    require(!PortableHelperPipe::ConnectInputCleanupClient(
                instance, connection, 36, broker, 0, &error),
            "a different generation cannot attach to this cleanup endpoint");

    const auto executable = executable_path();
    const auto launch_client = [&](bool worker_client,
                                   const PortableHelperInstanceId& channel_id,
                                   PROCESS_INFORMATION* process) {
        std::wstring command = L"\"" + executable + L"\" ";
        if (worker_client) {
            command += L"--portable-helper-session-worker-client ";
            command += widen(hex_encode(instance.data(), instance.size())) + L" ";
            command += widen(hex_encode(channel_id.data(), channel_id.size())) + L" ";
        } else {
            command += L"--portable-helper-pipe-client ";
            command += widen(hex_encode(instance.data(), instance.size())) + L" ";
        }
        command += std::to_wstring(broker.process_id) + L" " +
                   std::to_wstring(broker.creation_time);
        std::vector<wchar_t> command_line(command.begin(), command.end());
        command_line.push_back(L'\0');
        STARTUPINFOW startup{sizeof(startup)};
        return CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                              nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                              &startup, process) != FALSE;
    };

    PROCESS_INFORMATION control_client{}, worker_client{};
    require(launch_client(false, {}, &control_client),
            "launch isolated client for the broker control endpoint");
    CloseHandle(control_client.hThread);
    const auto terminate_if_live = [](HANDLE process) {
        if (process != nullptr && process != INVALID_HANDLE_VALUE &&
            WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
            TerminateProcess(process, ERROR_CANCELLED);
            (void)WaitForSingleObject(process, 5000);
        }
    };
    try {
        require(launch_client(true, connection, &worker_client),
                "launch an isolated client for the session-worker endpoint");
        CloseHandle(worker_client.hThread);

        PortableHelperProcessIdentity expected_control, expected_worker;
        require(query_portable_helper_process_identity(
                    control_client.dwProcessId, &expected_control, &error) &&
                    query_portable_helper_process_identity(
                        worker_client.dwProcessId, &expected_worker, &error),
                "capture exact child identities before accepting either pipe");
        require(control->Accept(expected_control, 5000, &error) &&
                    worker->Accept(expected_worker, 5000, &error),
                "each endpoint authenticates only its own process connection");

        PortableHelperMessage challenge;
        challenge.type = PortableHelperMessageType::ServiceChallenge;
        challenge.request_id = 77;
        challenge.payload = {1, 2, 3};
        require(control->Send(challenge, 5000, &error),
                "send a control-channel challenge independently");
        require(worker->Send(std::move(challenge), 5000, &error),
                "send a session-worker challenge independently");

        PortableHelperMessage control_ack, worker_ack;
        require(control->Receive(&control_ack, 5000, &error) &&
                    control_ack.request_id == 77 &&
                    control_ack.payload == std::vector<uint8_t>({4, 5, 6}) &&
                    worker->Receive(&worker_ack, 5000, &error) &&
                    worker_ack.request_id == 77 &&
                    worker_ack.payload == std::vector<uint8_t>({4, 5, 6}),
                "control and worker pipes keep independent authenticated traffic");

        PortableHelperCapturedFrame original_frame;
        original_frame.width = 1024;
        original_frame.height = 1024;
        original_frame.frame_number = 0x1020304050607080ull;
        std::vector<uint8_t> bgra(
            static_cast<size_t>(original_frame.width) *
            original_frame.height * 4);
        uint32_t noise = 0x6d2b79f5u;
        for (size_t pixel = 0; pixel < bgra.size(); pixel += 4) {
            noise ^= noise << 13;
            noise ^= noise >> 17;
            noise ^= noise << 5;
            bgra[pixel] = static_cast<uint8_t>(noise);
            bgra[pixel + 1] = static_cast<uint8_t>(noise >> 8);
            bgra[pixel + 2] = static_cast<uint8_t>(noise >> 16);
            bgra[pixel + 3] = 255;
        }
        require(encode_png_bgra(bgra.data(), original_frame.width,
                                original_frame.height,
                                original_frame.width * 4,
                                original_frame.png, &error) &&
                    original_frame.png.size() > kPortableHelperMaxPayloadBytes,
                "encode a valid PNG large enough to require multiple IPC frames");
        PortableHelperGrant frame_grant;
        frame_grant.instance_id = instance;
        frame_grant.connection_id = connection;
        frame_grant.generation = 7;
        frame_grant.windows_session_id = broker.session_id;
        frame_grant.operations = static_cast<uint32_t>(
            PortableHelperOperation::CaptureFrames);
        std::vector<PortableHelperMessage> frame_chunks;
        require(make_portable_helper_capture_frame_chunks(
                    frame_grant, 79, original_frame, &frame_chunks, &error) &&
                    frame_chunks.size() > 1,
                "split a captured PNG into grant-scoped bounded chunks");
        PortableHelperMessage transfer_begin;
        transfer_begin.type = PortableHelperMessageType::Acknowledgement;
        transfer_begin.request_id = 78;
        const uint32_t chunk_count =
            static_cast<uint32_t>(frame_chunks.size());
        for (unsigned shift = 0; shift < 32; shift += 8)
            transfer_begin.payload.push_back(
                static_cast<uint8_t>(chunk_count >> shift));
        require(worker->Send(std::move(transfer_begin), 5000, &error),
                "announce the bounded chunk count to the isolated worker peer");
        PortableHelperMessage transfer_ready;
        require(worker->Receive(&transfer_ready, 5000, &error) &&
                    transfer_ready.type ==
                        PortableHelperMessageType::Acknowledgement &&
                    transfer_ready.request_id == 78 &&
                    transfer_ready.payload == std::vector<uint8_t>{1},
                "worker peer is ready for the PNG chunk roundtrip");
        require(send_portable_helper_captured_frame(
                    *worker, frame_grant, 79, original_frame, 5000, &error),
                "send the bounded PNG response over the authenticated pipe");
        PortableHelperCapturedFrame returned_frame;
        require(receive_portable_helper_captured_frame(
                    *worker, frame_grant, 79, &returned_frame, 5000, &error) &&
                    returned_frame.width == original_frame.width &&
                    returned_frame.height == original_frame.height &&
                    returned_frame.frame_number == original_frame.frame_number &&
                    returned_frame.png == original_frame.png,
                "reassemble an exact greater-than-1-MiB PNG pipe roundtrip");

        std::vector<PortableHelperMessage> echoed_chunks;
        require(make_portable_helper_capture_frame_chunks(
                    frame_grant, 79, returned_frame, &echoed_chunks, &error),
                "recreate captured-frame chunks for malformed-order checks");
        auto reordered_chunks = echoed_chunks;
        std::swap(reordered_chunks[0], reordered_chunks[1]);
        require(!reassemble_portable_helper_capture_frame_chunks(
                    frame_grant, 79, reordered_chunks, &returned_frame, &error) &&
                    returned_frame.png.empty(),
                "reject reordered PNG chunks and clear partial output");
        auto wrong_scope_chunks = echoed_chunks;
        wrong_scope_chunks[0].payload[0] ^= 0x01;
        require(!reassemble_portable_helper_capture_frame_chunks(
                    frame_grant, 79, wrong_scope_chunks, &returned_frame,
                    &error),
                "reject PNG chunks bound to a different connection");
        auto truncated_chunks = echoed_chunks;
        truncated_chunks.back().payload.pop_back();
        require(!reassemble_portable_helper_capture_frame_chunks(
                    frame_grant, 79, truncated_chunks, &returned_frame,
                    &error),
                "reject truncated PNG chunk payloads");

        require(WaitForSingleObject(control_client.hProcess, 5000) ==
                    WAIT_OBJECT_0 &&
                    WaitForSingleObject(worker_client.hProcess, 5000) ==
                    WAIT_OBJECT_0,
                "both isolated channel peers exit after their own exchange");
        DWORD control_exit = 1, worker_exit = 1;
        require(GetExitCodeProcess(control_client.hProcess, &control_exit) &&
                    GetExitCodeProcess(worker_client.hProcess, &worker_exit) &&
                    control_exit == 0 && worker_exit == 0,
                "both authenticated channel exchanges complete successfully");
    } catch (...) {
        terminate_if_live(control_client.hProcess);
        terminate_if_live(worker_client.hProcess);
        CloseHandle(control_client.hProcess);
        if (worker_client.hProcess != nullptr)
            CloseHandle(worker_client.hProcess);
        throw;
    }
    CloseHandle(control_client.hProcess);
    CloseHandle(worker_client.hProcess);
}

void portable_helper_session_worker_handshake() {
    using namespace chast::host;
    PortableHelperProcessIdentity broker;
    std::wstring logon_sid;
    std::string error;
    require(current_portable_helper_process_identity(&broker, &error) &&
                broker.session_id != 0 &&
                current_portable_helper_logon_sid(&logon_sid, &error) &&
                logon_sid == broker.logon_sid,
            "session-worker handshake captures its interactive broker identity");

    PortableHelperServiceSpec spec;
    require(secure_random(spec.instance_id.data(), spec.instance_id.size()),
            "session-worker handshake generates a helper instance ID");
    PortableHelperConnectionId connection{};
    require(secure_random(connection.data(), connection.size()),
            "session-worker handshake generates a connection generation scope");
    spec.executable_path = executable_path();
    spec.parent = broker;

    constexpr uint32_t operations =
        static_cast<uint32_t>(PortableHelperOperation::CaptureFrames) |
        static_cast<uint32_t>(PortableHelperOperation::SendKeyboardInput);
    PortableHelperAuthorization authorization;
    PortableHelperGrant grant;
    require(begin_local_approval_test_grant(
                authorization, spec.instance_id, connection,
                broker.session_id, operations, &grant, &error),
            "create a test capability after simulated local approval");

    std::unique_ptr<PortableHelperPipe> channel;
    HANDLE worker_process = nullptr;
    PortableHelperProcessIdentity worker_identity;
    struct Cleanup final {
        HANDLE* process;
        std::unique_ptr<PortableHelperPipe>* channel;
        ~Cleanup() {
            if (channel != nullptr) channel->reset();
            if (process == nullptr || *process == nullptr ||
                *process == INVALID_HANDLE_VALUE)
                return;
            if (WaitForSingleObject(*process, 0) != WAIT_OBJECT_0) {
                (void)TerminateProcess(*process, ERROR_CANCELLED);
                (void)WaitForSingleObject(*process, 5000);
            }
            CloseHandle(*process);
            *process = nullptr;
        }
    } cleanup{&worker_process, &channel};

    const std::wstring executable = spec.executable_path;
    const auto launcher = [&](const PortableHelperServiceSpec& launch_spec,
                              const PortableHelperGrant& launch_grant,
                              HANDLE* process, std::string* launch_error) {
        std::wstring command = L"\"" + executable +
            L"\" --portable-helper-session-worker-auth-client " +
            widen(hex_encode(launch_spec.instance_id.data(),
                             launch_spec.instance_id.size())) + L" " +
            widen(hex_encode(launch_grant.connection_id.data(),
                             launch_grant.connection_id.size())) + L" " +
            std::to_wstring(broker.process_id) + L" " +
            std::to_wstring(broker.creation_time);
        std::vector<wchar_t> command_line(command.begin(), command.end());
        command_line.push_back(L'\0');
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION created{};
        if (!CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                            nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                            &startup, &created)) {
            if (launch_error != nullptr)
                *launch_error = "cannot launch isolated session-worker test peer";
            return false;
        }
        CloseHandle(created.hThread);
        *process = created.hProcess;
        return true;
    };

    require(start_portable_helper_session_worker_channel(
                spec, authorization, grant, launcher, 5000, &channel,
                &worker_process, &worker_identity, &error),
            "launch, authenticate and complete WorkerReady on the session pipe");
    require(channel != nullptr && worker_process != nullptr &&
                worker_identity.process_id == GetProcessId(worker_process) &&
                worker_identity.session_id == broker.session_id &&
                _wcsicmp(worker_identity.image_path.c_str(),
                         spec.executable_path.c_str()) == 0 &&
                authorization.state() ==
                    PortableHelperAuthorizationState::Ready,
            "the coordinator returns only the exact ready worker and channel");

    require(send_portable_helper_capture_request(
                *channel, authorization, grant, 501, 5000, &error),
            "the ready session worker accepts a scoped capture request");
    PortableHelperCapturedFrame captured;
    require(receive_portable_helper_captured_frame(
                *channel, grant, 501, &captured, 5000, &error) &&
                captured.width == 2 && captured.height == 2 &&
                captured.frame_number == 23 && !captured.png.empty(),
            "the session worker returns the leased capture as bounded PNG chunks");

    InputEvent key;
    key.kind = InputKind::Key;
    key.key.action = KeyAction::Down;
    key.key.hid_usage = 0x04;
    require(send_portable_helper_input_request(
                *channel, authorization, grant, 502, key, 5000, &error),
            "the ready session worker accepts a typed keyboard input request");
    PortableHelperMessage input_ack;
    require(channel->Receive(&input_ack, 5000, &error) &&
                input_ack.type == PortableHelperMessageType::Acknowledgement &&
                input_ack.request_id == 502 &&
                input_ack.payload == std::vector<uint8_t>{1},
            "the session worker acknowledges input only after its adapter completes");

    bool released = false;
    PortableHelperWorkerRevocationCallbacks callbacks;
    require(make_win32_portable_helper_revocation_callbacks(
                worker_process, channel,
                [&](std::string*) {
                    released = true;
                    return true;
                },
                &callbacks, &error),
            "bind session-worker cleanup to the authenticated process and pipe");
    require(revoke_portable_helper_worker(authorization, callbacks, 1000, 5000,
                                          &error),
            "revoke and stop the authenticated session worker in bounded order");
    DWORD exit_code = 1;
    require(released && authorization.state() ==
                             PortableHelperAuthorizationState::Revoked &&
                channel == nullptr &&
                WaitForSingleObject(worker_process, 0) == WAIT_OBJECT_0 &&
                GetExitCodeProcess(worker_process, &exit_code) && exit_code == 0,
            "revocation releases input only after the session worker exits");
}

void portable_helper_supervisor_releases_input_after_worker_exit_without_ack() {
    using namespace chast::host;
    PortableHelperProcessIdentity broker;
    std::string error;
    require(current_portable_helper_process_identity(&broker, &error) &&
                broker.session_id != 0,
            "worker cleanup-ack test captures its interactive broker identity");

    PortableHelperInstanceId instance{};
    PortableHelperConnectionId connection{};
    require(secure_random(instance.data(), instance.size()) &&
                secure_random(connection.data(), connection.size()),
            "worker cleanup-ack test generates scoped endpoint identifiers");
    auto channel = PortableHelperPipe::CreateSessionWorkerServer(
        instance, connection, broker.logon_sid, &error);
    require(channel != nullptr,
            "create an authenticated worker pipe for missing cleanup acknowledgement");

    const auto executable = executable_path();
    std::wstring command = L"\"" + executable +
        L"\" --portable-helper-session-worker-no-stop-ack-client " +
        widen(hex_encode(instance.data(), instance.size())) + L" " +
        widen(hex_encode(connection.data(), connection.size())) + L" " +
        std::to_wstring(broker.process_id) + L" " +
        std::to_wstring(broker.creation_time);
    std::vector<wchar_t> command_line(command.begin(), command.end());
    command_line.push_back(L'\0');
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION created{};
    require(CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                           nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                           &startup, &created) != FALSE,
            "launch an isolated worker peer that deliberately omits cleanup acknowledgement");
    CloseHandle(created.hThread);
    HANDLE worker_process = created.hProcess;
    struct Cleanup final {
      std::unique_ptr<PortableHelperPipe>* channel;
      HANDLE* process;
      ~Cleanup() {
        if (channel != nullptr) channel->reset();
        if (process == nullptr || *process == nullptr) return;
        if (WaitForSingleObject(*process, 0) != WAIT_OBJECT_0) {
          (void)TerminateProcess(*process, ERROR_CANCELLED);
          (void)WaitForSingleObject(*process, 5000);
        }
        CloseHandle(*process);
        *process = nullptr;
      }
    } cleanup{&channel, &worker_process};

    PortableHelperProcessIdentity worker;
    const bool queried_worker = query_portable_helper_process_identity(
        GetProcessId(worker_process), &worker, &error);
    if (!queried_worker)
        std::fprintf(stderr, "query missing-ack worker identity: %s\n",
                     error.c_str());
    require(queried_worker,
            "query the exact child before requesting worker cleanup");
    error.clear();
    const bool authenticated_worker = channel->Accept(worker, 5000, &error);
    if (!authenticated_worker) {
        DWORD child_exit_code = STILL_ACTIVE;
        (void)GetExitCodeProcess(worker_process, &child_exit_code);
        std::fprintf(stderr,
                     "authenticate missing-ack worker pipe peer: %s "
                     "(child exit code %lu)\n",
                     error.c_str(), static_cast<unsigned long>(child_exit_code));
    }
    require(authenticated_worker,
            "authenticate the exact child before requesting worker cleanup");

    PortableHelperAuthorization authorization;
    PortableHelperGrant grant;
    constexpr uint32_t input_operations = static_cast<uint32_t>(
        PortableHelperOperation::SendKeyboardInput);
    require(begin_local_approval_test_grant(
                authorization, instance, connection, broker.session_id,
                input_operations, &grant, &error),
            "create a scoped input grant for the no-ack shutdown case");
    PortableHelperSecret proof{};
    PortableHelperProcessIdentity authenticated_peer;
    require(make_portable_helper_worker_ready_proof(grant, &proof, &error) &&
                channel->AuthenticatedPeer(&authenticated_peer, &error) &&
                authorization.ConfirmWorkerReady(grant, worker,
                                                  authenticated_peer, proof,
                                                  &error),
            "mark only the authenticated worker process ready for revocation");
    SecureZeroMemory(proof.data(), proof.size());

    bool external_release_called = false;
    PortableHelperWorkerRevocationCallbacks callbacks;
    require(make_win32_portable_helper_revocation_callbacks(
                worker_process, channel,
                [&](std::string*) {
                  external_release_called = true;
                  return true;
                },
                &callbacks, &error),
            "bind Stop and input-release callbacks to the authenticated worker");
    std::string release_error;
    require(!callbacks.release_input(&release_error) &&
                !external_release_called && !release_error.empty(),
            "external input cleanup is blocked while the worker may still inject");
    const bool revoked = revoke_portable_helper_worker(
        authorization, callbacks, 1000, 5000, &error);
    require(!revoked && !error.empty() &&
                authorization.state() ==
                    PortableHelperAuthorizationState::Revoked &&
                external_release_called && channel == nullptr &&
                WaitForSingleObject(worker_process, 0) == WAIT_OBJECT_0,
            "missing Stop acknowledgement is reported, but input is released after confirmed worker exit");
}

void portable_helper_winlogon_token_fail_closed() {
    using namespace chast::host;
    PortableHelperProcessIdentity parent;
    std::string error;
    require(current_portable_helper_process_identity(&parent, &error) &&
                parent.session_id != 0,
            "winlogon-token policy test runs under an interactive parent");

    PortableHelperInstanceId instance{};
    require(secure_random(instance.data(), instance.size()),
            "winlogon-token policy test generates a helper instance");
    std::wstring staging_directory;
    std::wstring staged_image;
    require(portable_helper_staging_paths(instance, &staging_directory,
                                           &staged_image, &error),
            "derive a canonical staged helper path without creating files");
    PortableHelperServiceSpec spec;
    require(make_portable_helper_service_spec(instance, staged_image, parent,
                                              &spec, &error),
            "bind the test worker-token request to the interactive parent");

    HANDLE token = nullptr;
    error.clear();
    const bool opened = open_portable_helper_session_worker_token(
        spec, &token, &error);
    if (token != nullptr) CloseHandle(token);
    require(!opened && token == nullptr && !error.empty(),
            "an interactive host process cannot obtain the Session 0 SYSTEM worker token");

    PortableHelperGrant grant;
    grant.instance_id = instance;
    require(secure_random(grant.connection_id.data(), grant.connection_id.size()),
            "worker launch policy test creates a scoped connection ID");
    grant.generation = 1;
    grant.windows_session_id = parent.session_id;
    grant.operations = static_cast<uint32_t>(PortableHelperOperation::CaptureFrames);
    HANDLE process = nullptr;
    error.clear();
    const bool launched = launch_portable_helper_session_worker_process(
        spec, grant, &process, &error);
    if (process != nullptr) {
        TerminateProcess(process, ERROR_CANCELLED);
        WaitForSingleObject(process, 5000);
        CloseHandle(process);
    }
    require(!launched && process == nullptr && !error.empty(),
            "an interactive host process cannot launch a SYSTEM desktop worker");
}

void portable_helper_session_worker_rejects_forged_ready() {
    using namespace chast::host;
    PortableHelperProcessIdentity broker;
    std::wstring logon_sid;
    std::string error;
    require(current_portable_helper_process_identity(&broker, &error) &&
                broker.session_id != 0 &&
                current_portable_helper_logon_sid(&logon_sid, &error) &&
                logon_sid == broker.logon_sid,
            "negative worker-start test captures the broker logon identity");

    PortableHelperServiceSpec spec;
    require(secure_random(spec.instance_id.data(), spec.instance_id.size()),
            "negative worker-start test generates a helper instance ID");
    PortableHelperConnectionId connection{};
    require(secure_random(connection.data(), connection.size()),
            "negative worker-start test generates a connection ID");
    spec.executable_path = executable_path();
    spec.parent = broker;
    PortableHelperAuthorization authorization;
    PortableHelperGrant grant;
    const uint32_t operations =
        static_cast<uint32_t>(PortableHelperOperation::CaptureFrames) |
        static_cast<uint32_t>(PortableHelperOperation::SendKeyboardInput);
    require(begin_local_approval_test_grant(
                authorization, spec.instance_id, connection,
                broker.session_id, operations, &grant, &error),
            "negative worker-start test creates a scoped pending grant");

    std::unique_ptr<PortableHelperPipe> channel;
    HANDLE worker_process = nullptr;
    PortableHelperProcessIdentity worker_identity;
    struct Cleanup final {
        HANDLE* process;
        std::unique_ptr<PortableHelperPipe>* channel;
        ~Cleanup() {
            if (channel != nullptr) channel->reset();
            if (process == nullptr || *process == nullptr ||
                *process == INVALID_HANDLE_VALUE)
                return;
            if (WaitForSingleObject(*process, 0) != WAIT_OBJECT_0) {
                (void)TerminateProcess(*process, ERROR_CANCELLED);
                (void)WaitForSingleObject(*process, 5000);
            }
            CloseHandle(*process);
            *process = nullptr;
        }
    } cleanup{&worker_process, &channel};

    bool launched = false;
    auto mismatched = grant;
    ++mismatched.windows_session_id;
    const PortableHelperSessionWorkerLauncher should_not_launch =
        [&](const PortableHelperServiceSpec&, const PortableHelperGrant&,
            HANDLE*, std::string*) {
          launched = true;
          return false;
        };
    require(!start_portable_helper_session_worker_channel(
                spec, authorization, mismatched, should_not_launch, 100, &channel,
                &worker_process, &worker_identity, &error) &&
                !launched && channel == nullptr && worker_process == nullptr &&
                authorization.state() ==
                    PortableHelperAuthorizationState::AwaitingWorkerReady,
            "a grant targeting another session is rejected before process launch");

    const std::wstring executable = spec.executable_path;
    const PortableHelperSessionWorkerLauncher forged_ready_launcher =
        [&](const PortableHelperServiceSpec& launch_spec,
            const PortableHelperGrant& launch_grant, HANDLE* process,
            std::string* launch_error) {
          std::wstring command = L"\"" + executable +
              L"\" --portable-helper-session-worker-bad-ready-client " +
              widen(hex_encode(launch_spec.instance_id.data(),
                               launch_spec.instance_id.size())) + L" " +
              widen(hex_encode(launch_grant.connection_id.data(),
                               launch_grant.connection_id.size())) + L" " +
              std::to_wstring(broker.process_id) + L" " +
              std::to_wstring(broker.creation_time);
          std::vector<wchar_t> command_line(command.begin(), command.end());
          command_line.push_back(L'\0');
          STARTUPINFOW startup{sizeof(startup)};
          PROCESS_INFORMATION created{};
          if (!CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                              nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                              &startup, &created)) {
            if (launch_error != nullptr)
              *launch_error = "cannot launch forged WorkerReady test peer";
            return false;
          }
          CloseHandle(created.hThread);
          *process = created.hProcess;
          return true;
        };
    require(!start_portable_helper_session_worker_channel(
                spec, authorization, grant, forged_ready_launcher, 5000, &channel,
                &worker_process, &worker_identity, &error) &&
                channel == nullptr && worker_process == nullptr &&
                authorization.state() ==
                    PortableHelperAuthorizationState::Revoked,
            "invalid WorkerReady proof is rejected, child terminated and grant revoked");
}

void portable_helper_pipe_transport() {
    using namespace chast::host;
    PortableHelperProcessIdentity parent;
    std::string error;
    require(current_portable_helper_process_identity(&parent, &error),
            "query the helper IPC host process identity");
    require(!parent.logon_sid.empty(),
            "helper process identity includes its Windows logon SID");
    std::wstring authorized_logon_sid;
    require(current_portable_helper_logon_sid(&authorized_logon_sid, &error) &&
                authorized_logon_sid == parent.logon_sid,
            "derive the pipe ACL SID explicitly from the authorized interactive token");
    PortableHelperInstanceId instance_id{};
    require(secure_random(instance_id.data(), instance_id.size()) &&
                std::any_of(instance_id.begin(), instance_id.end(),
                            [](uint8_t byte) { return byte != 0; }),
            "generate a unique helper IPC instance id");
    require(!PortableHelperPipe::CreateServer(instance_id, L"not-a-sid", &error),
            "reject an invalid explicitly authorized logon SID");
    auto pipe = PortableHelperPipe::CreateServer(instance_id, authorized_logon_sid,
                                                  &error);
    require(pipe != nullptr, "create a local helper pipe restricted to SYSTEM, administrators and the host logon");
    PortableHelperProcessIdentity unauthenticated_peer;
    require(!pipe->AuthenticatedPeer(&unauthenticated_peer, &error),
            "a new server pipe exposes no peer identity before Accept");
    PortableHelperMessage premature;
    premature.type = PortableHelperMessageType::ServiceChallenge;
    premature.request_id = 1;
    require(!pipe->Send(std::move(premature), 100, &error),
            "an unaccepted server pipe cannot send protocol messages");

    const auto executable = executable_path();
    const auto launch_client = [&](const PortableHelperInstanceId& client_instance,
                                   bool reject_server, bool idle = false) {
        std::wstring command = L"\"" + executable +
            L"\" --portable-helper-pipe-client " +
            widen(hex_encode(client_instance.data(), client_instance.size())) + L" " +
            std::to_wstring(parent.process_id) + L" " +
            std::to_wstring(parent.creation_time);
        if (reject_server) command += L" --reject-server-logon-sid";
        if (idle) command += L" --idle-pipe-client";
        std::vector<wchar_t> command_line(command.begin(), command.end());
        command_line.push_back(L'\0');
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION process{};
        require(CreateProcessW(executable.c_str(), command_line.data(), nullptr, nullptr,
                               FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                               &process) != FALSE,
                "launch the isolated local IPC client process");
        CloseHandle(process.hThread);
        return process;
    };
    PROCESS_INFORMATION child = launch_client(instance_id, false);
    PortableHelperProcessIdentity expected_child;
    require(query_portable_helper_process_identity(child.dwProcessId,
                                                    &expected_child, &error),
            "query the exact expected helper client identity");
    require(pipe->Accept(expected_child, 5000, &error),
            "accept only the expected PID, session, image, creation time and SID");
    PortableHelperProcessIdentity authenticated_child;
    require(pipe->AuthenticatedPeer(&authenticated_child, &error) &&
                authenticated_child.process_id == expected_child.process_id &&
                authenticated_child.creation_time == expected_child.creation_time,
            "the pipe retains the OS-measured identity of its authenticated peer");
    PortableHelperMessage challenge;
    challenge.type = PortableHelperMessageType::ServiceChallenge;
    challenge.request_id = 77;
    challenge.payload = {1, 2, 3};
    PortableHelperMessage invalid;
    invalid.type = PortableHelperMessageType::ServiceChallenge;
    invalid.payload.resize(kPortableHelperMaxPayloadBytes + 1);
    require(!pipe->Send(std::move(invalid), 5000, &error),
            "reject an oversized outgoing helper message locally");
    require(pipe->Send(std::move(challenge), 5000, &error),
            "a locally rejected frame does not consume the next send sequence");
    PortableHelperMessage acknowledgement;
    require(pipe->Receive(&acknowledgement, 5000, &error) &&
                acknowledgement.type == PortableHelperMessageType::Acknowledgement &&
                acknowledgement.request_id == 77 &&
                acknowledgement.payload == std::vector<uint8_t>{4, 5, 6},
            "receive the child acknowledgement with independent sequence checks");
    require(WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0,
            "portable helper IPC client exits after the exchange");
    DWORD exit_code = 1;
    require(GetExitCodeProcess(child.hProcess, &exit_code) && exit_code == 0,
            "portable helper IPC client verified the server identity and frame");
    CloseHandle(child.hProcess);
    require(!pipe->Receive(&acknowledgement, 1000, &error),
            "a disconnected helper peer terminates pending receive");
    require(!pipe->Send(std::move(challenge), 1000, &error),
            "a disconnected helper pipe cannot be reused");

    PortableHelperInstanceId timeout_instance{};
    require(secure_random(timeout_instance.data(), timeout_instance.size()),
            "generate a helper instance id for timeout cleanup");
    auto timed_out = PortableHelperPipe::CreateServer(
        timeout_instance, authorized_logon_sid, &error);
    require(timed_out != nullptr, "create a helper pipe for accept-timeout coverage");
    const auto timeout_started = std::chrono::steady_clock::now();
    require(!timed_out->Accept(parent, 50, &error),
            "accept returns false when no helper client connects before its deadline");
    require(std::chrono::steady_clock::now() - timeout_started <
                std::chrono::seconds(2),
            "accept timeout cancels pending pipe I/O promptly");
    auto reclaimed = PortableHelperPipe::CreateServer(
        timeout_instance, authorized_logon_sid, &error);
    require(reclaimed != nullptr,
            "timed-out accept closes its endpoint so the instance can be reclaimed");

    PortableHelperInstanceId mismatch_instance{};
    require(secure_random(mismatch_instance.data(), mismatch_instance.size()),
            "generate a helper instance id for peer-identity rejection");
    auto mismatch_server = PortableHelperPipe::CreateServer(
        mismatch_instance, authorized_logon_sid, &error);
    require(mismatch_server != nullptr,
            "create a helper pipe for exact peer-identity rejection");
    PROCESS_INFORMATION mismatch_child = launch_client(mismatch_instance, true);
    PortableHelperProcessIdentity expected_mismatch_child;
    require(query_portable_helper_process_identity(
                mismatch_child.dwProcessId, &expected_mismatch_child, &error),
            "query the helper client identity in peer-rejection coverage");
    require(mismatch_server->Accept(expected_mismatch_child, 5000, &error),
            "the test peer identity is established before client-side server rejection");
    require(WaitForSingleObject(mismatch_child.hProcess, 5000) == WAIT_OBJECT_0,
            "client exits after rejecting the mismatched expected server identity");
    DWORD mismatch_exit_code = 1;
    require(GetExitCodeProcess(mismatch_child.hProcess, &mismatch_exit_code) &&
                mismatch_exit_code == 0,
            "client rejects the server whose interactive logon SID does not match");
    CloseHandle(mismatch_child.hProcess);
    require(!mismatch_server->Receive(&acknowledgement, 1000, &error),
            "peer identity rejection leaves no reusable server connection");

    PortableHelperInstanceId receive_timeout_instance{};
    require(secure_random(receive_timeout_instance.data(),
                          receive_timeout_instance.size()),
            "generate an instance id for read-timeout cleanup");
    auto receive_timeout_server = PortableHelperPipe::CreateServer(
        receive_timeout_instance, authorized_logon_sid, &error);
    require(receive_timeout_server != nullptr,
            "create a pipe for receive-timeout coverage");
    PROCESS_INFORMATION idle_child = launch_client(receive_timeout_instance,
                                                   false, true);
    PortableHelperProcessIdentity expected_idle_child;
    require(query_portable_helper_process_identity(
                idle_child.dwProcessId, &expected_idle_child, &error),
            "query the idle helper client identity");
    require(receive_timeout_server->Accept(expected_idle_child, 5000, &error),
            "accept the idle local helper client");
    require(!receive_timeout_server->Receive(&acknowledgement, 50, &error),
            "receive returns false when no frame arrives before its deadline");
    require(!receive_timeout_server->Send(std::move(challenge), 1000, &error),
            "a receive-timeout pipe is closed and cannot be reused");
    require(WaitForSingleObject(idle_child.hProcess, 5000) == WAIT_OBJECT_0,
            "idle child exits after the timed-out server closes the pipe");
    DWORD idle_exit_code = 1;
    require(GetExitCodeProcess(idle_child.hProcess, &idle_exit_code) &&
                idle_exit_code == 0,
            "idle child observed clean timeout teardown");
    CloseHandle(idle_child.hProcess);
}

void portable_helper_authorization_pipe() {
    using namespace chast::host;
    PortableHelperProcessIdentity parent;
    std::string error;
    require(current_portable_helper_process_identity(&parent, &error) &&
                parent.session_id != 0,
            "authorization handshake runs under an interactive parent session");
    std::wstring authorized_logon_sid;
    require(current_portable_helper_logon_sid(&authorized_logon_sid, &error),
            "read the current logon SID for the isolated authorization pipe");
    PortableHelperInstanceId instance{};
    PortableHelperConnectionId connection{};
    require(secure_random(instance.data(), instance.size()) &&
                secure_random(connection.data(), connection.size()),
            "generate fresh helper and connection identifiers");
    auto pipe = PortableHelperPipe::CreateServer(instance, authorized_logon_sid,
                                                  &error);
    require(pipe != nullptr,
            "create a local authorization pipe scoped to the current logon");

    const auto executable = executable_path();
    std::wstring command = L"\"" + executable +
        L"\" --portable-helper-supervisor-client " +
        widen(hex_encode(instance.data(), instance.size())) + L" " +
        std::to_wstring(parent.process_id) + L" " +
        std::to_wstring(parent.creation_time);
    std::vector<wchar_t> command_line(command.begin(), command.end());
    command_line.push_back(L'\0');
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    require(CreateProcessW(executable.c_str(), command_line.data(), nullptr,
                           nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                           &startup, &child) != FALSE,
            "launch an isolated local worker-protocol peer");
    CloseHandle(child.hThread);
    PortableHelperProcessIdentity expected_worker;
    require(query_portable_helper_process_identity(child.dwProcessId,
                                                    &expected_worker, &error),
            "capture the worker process identity expected by the pipe server");
    require(pipe->Accept(expected_worker, 5000, &error),
            "accept only the exact local worker PID and token identity");
    PortableHelperProcessIdentity authenticated_worker;
    require(pipe->AuthenticatedPeer(&authenticated_worker, &error) &&
                authenticated_worker.process_id == expected_worker.process_id &&
                authenticated_worker.creation_time == expected_worker.creation_time,
            "WorkerReady consumes the process identity captured by pipe authentication");

    constexpr uint32_t operations =
        static_cast<uint32_t>(PortableHelperOperation::CaptureFrames) |
        static_cast<uint32_t>(PortableHelperOperation::SendKeyboardInput);
    PortableHelperAuthorization authorization;
    PortableHelperGrant grant;
    require(begin_local_approval_test_grant(
                authorization, instance, connection, parent.session_id,
                operations, &grant, &error),
            "issue a generation-scoped test grant after simulated local approval");
    require(send_portable_helper_grant(*pipe, grant, 5000, &error),
            "send the fixed-size secret grant only over the authenticated pipe");
    require(receive_portable_helper_worker_ready(
                *pipe, authorization, grant, expected_worker, 5000, &error),
            "accept WorkerReady only after process identity and HMAC proof checks");
    {
        PortableHelperAuthorization::OperationLease input_lease;
        PortableHelperOperation input_operation{};
        InputEvent input_event;
        require(receive_portable_helper_desktop_request(
                    *pipe, authorization, &input_lease, &input_operation,
                    &input_event, 5000, &error) &&
                    input_operation ==
                        PortableHelperOperation::SendKeyboardInput &&
                    input_event.kind == InputKind::Key &&
                    input_event.key.hid_usage == 0x04,
                "authenticated IPC routes each typed input through the capability lease gate");
    }
    PortableHelperMessage desktop_ack;
    desktop_ack.type = PortableHelperMessageType::Acknowledgement;
    desktop_ack.request_id = 177;
    desktop_ack.payload = {1};
    require(pipe->Send(std::move(desktop_ack), 5000, &error),
            "acknowledge the typed desktop request only after validation");
    require(send_portable_helper_capture_request(
                *pipe, authorization, grant, 178, 5000, &error),
            "send a frame-capture request through the capability-scoped pipe API");
    PortableHelperMessage capture_ack;
    require(pipe->Receive(&capture_ack, 5000, &error) &&
                capture_ack.type == PortableHelperMessageType::Acknowledgement &&
                capture_ack.request_id == 178 &&
                capture_ack.payload == std::vector<uint8_t>{2},
            "isolated worker receives the typed capture request and replies");
    InputEvent forwarded_key;
    forwarded_key.kind = InputKind::Key;
    forwarded_key.key.action = KeyAction::Down;
    forwarded_key.key.hid_usage = 0x04;
    require(send_portable_helper_input_request(
                *pipe, authorization, grant, 179, forwarded_key, 5000, &error),
            "send validated keyboard input through the capability-scoped pipe API");
    PortableHelperMessage input_ack;
    require(pipe->Receive(&input_ack, 5000, &error) &&
                input_ack.type == PortableHelperMessageType::Acknowledgement &&
                input_ack.request_id == 179 &&
                input_ack.payload == std::vector<uint8_t>{3},
            "isolated worker receives the fixed-schema input request");
    require(authorization.Authorize(instance, connection, parent.session_id,
                                    grant.generation,
                                    PortableHelperOperation::CaptureFrames) &&
                !authorization.Authorize(instance, connection, parent.session_id,
                                         grant.generation,
                                         PortableHelperOperation::SendPointerInput),
            "the live pipe handshake enables only the exact granted operation set");
    bool input_release_called = false;
    PortableHelperWorkerRevocationCallbacks callbacks;
    require(make_win32_portable_helper_revocation_callbacks(
                child.hProcess, pipe,
                [&](std::string*) {
                    input_release_called = true;
                    return true;
                },
                &callbacks, &error),
            "bind revocation to the test-owned worker handle and authenticated pipe");
    const bool revoked = revoke_portable_helper_worker(
        authorization, callbacks, 1000, 5000, &error);
    if (!revoked) {
        if (WaitForSingleObject(child.hProcess, 0) != WAIT_OBJECT_0)
            TerminateProcess(child.hProcess, ERROR_CANCELLED);
        WaitForSingleObject(child.hProcess, 5000);
        CloseHandle(child.hProcess);
        require(false, "supervisor sends Stop and waits for the actual worker process");
    }
    require(input_release_called &&
                !authorization.Authorize(instance, connection, parent.session_id,
                                         grant.generation,
                                         PortableHelperOperation::CaptureFrames),
            "supervisor releases input only after revoking the live capability");
    require(WaitForSingleObject(child.hProcess, 0) == WAIT_OBJECT_0,
            "authenticated worker exits on the supervised Stop message");
    DWORD exit_code = 1;
    require(GetExitCodeProcess(child.hProcess, &exit_code) && exit_code == 0,
            "actual test worker completed the authenticated revoke protocol");
    CloseHandle(child.hProcess);
}

void elevation_handoff() {
    using namespace chast::host;
    struct ApprovalProbe final : IElevationTask {
        ElevationState result{0, ElevationCode::Pending, {}};
        int commits = 0;
        int cancellations = 0;
        ElevationState poll() override { return result; }
        void commit() override { ++commits; }
        void cancel() override {
            ++cancellations;
            result.code = ElevationCode::Cancelled;
        }
    };

    ElevationRequestContext approval_context;
    approval_context.connection_id = 77;
    approval_context.request_id = 12;
    approval_context.peer_address = "127.0.0.1:45000";
    approval_context.mode = SessionMode::Desktop;
    approval_context.permissions = kPermissionInput;
    bool connection_live = true;
    int starts = 0;
    auto approval_probe = std::make_shared<ApprovalProbe>();
    auto approval = LocalElevationApprovalTask::create(
        approval_context, GetCurrentThreadId(),
        [&](const ElevationRequestContext& context, std::string* error) {
            if (!connection_live || context.connection_id != 77 ||
                context.peer_address != "127.0.0.1:45000" ||
                context.mode != SessionMode::Desktop ||
                (context.permissions & kPermissionInput) == 0) {
                if (error) *error = "the original input controller is no longer live";
                return false;
            }
            return true;
        },
        [&]() -> std::shared_ptr<IElevationTask> {
            ++starts;
            return approval_probe;
        });
    require(approval && approval->poll().code == ElevationCode::Pending && starts == 0,
            "remote elevation starts pending without opening UAC");
    bool non_ui_approved = true;
    std::thread non_ui_approval([&] {
        non_ui_approved = approval->approve(nullptr);
    });
    non_ui_approval.join();
    require(!non_ui_approved && approval->approval_pending() && starts == 0,
            "only the bound local UI thread can approve and start UAC");
    std::string approval_error;
    require(approval->validate_for_approval(&approval_error) &&
                approval->approve(&approval_error) && starts == 1 &&
                approval->poll().code == ElevationCode::Pending,
            "local approval revalidates the original connection before starting UAC");
    approval->commit();
    require(approval_probe->commits == 1,
            "the local approval task forwards commit only after UAC has started");
    approval->cancel();
    require(approval_probe->cancellations == 1 &&
                approval->poll().code == ElevationCode::Cancelled,
            "disconnect or host cancellation reaches an already-started UAC task");

    starts = 0;
    connection_live = false;
    auto stale_approval = LocalElevationApprovalTask::create(
        approval_context, GetCurrentThreadId(),
        [&](const ElevationRequestContext&, std::string* error) {
            if (error) *error = "the requesting viewer disconnected";
            return false;
        },
        [&]() -> std::shared_ptr<IElevationTask> {
            ++starts;
            return std::make_shared<ApprovalProbe>();
        });
    require(stale_approval &&
                !stale_approval->validate_for_approval(&approval_error) &&
                !stale_approval->approve(&approval_error) && starts == 0,
            "a stale viewer cannot start the UAC handoff after the prompt was queued");
    require(stale_approval->poll().code == ElevationCode::Cancelled,
            "stale approval requests complete as cancelled");

    auto denied_approval = LocalElevationApprovalTask::create(
        approval_context, GetCurrentThreadId(),
        [](const ElevationRequestContext&, std::string*) { return true; },
        [&]() -> std::shared_ptr<IElevationTask> {
            ++starts;
            return std::make_shared<ApprovalProbe>();
        });
    require(denied_approval && denied_approval->deny() &&
                denied_approval->poll().code == ElevationCode::Denied && starts == 0,
            "local denial never calls the UAC starter");

    auto denied = ElevationHandoff::start([](const std::wstring&, DWORD& error) -> HANDLE {
        error = ERROR_CANCELLED; return nullptr;
    });
    require(until([&] { return denied->finished(); }) && denied->poll().code == ElevationCode::Cancelled,
            "local UAC cancellation completes without stopping the host");
    std::string error;
    require(!ElevatedChild::receive(std::wstring(32, L'0'), GetCurrentProcessId(), 1, &error, false),
            "child rejects a reused or forged parent creation time before IPC");

    const auto launch = [](const std::wstring& args, DWORD& error) -> HANDLE {
        const auto path = executable_path();
        auto command = L"\"" + path + L"\" " + args;
        STARTUPINFOW startup{sizeof(startup)}; PROCESS_INFORMATION process{};
        if (!CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                           nullptr, nullptr, &startup, &process)) { error = GetLastError(); return nullptr; }
        CloseHandle(process.hThread); return process.hProcess;
    };
    for (const bool wrong_identity : {false, true}) {
        Fixture f; f.config.settings.max_viewers = 1;
        const auto secret = generate_totp_secret();
        if (!wrong_identity) require(protect_totp_secret(secret, SecretScope::CurrentUser,
            f.config.settings.totp_secret, &error), "protect original user's two-factor secret");
        f.start();
        ElevationSnapshot snapshot;
        snapshot.settings = f.config.settings;
        snapshot.config_path = narrow((f.root / L"原主机.ini").wstring());
        snapshot.fingerprint = f.host->status().fingerprint;
        auto task = ElevationHandoff::start(launch, process_is_elevated());
        require(until([&] { return task->poll().code != ElevationCode::Pending; }, 10s) &&
                task->poll().code == ElevationCode::Restarting, "authenticate the actual child and duplicate original token");
        require(f.host->running(), "old listener stays alive throughout preparation");
        task->commit();
        f.host->stop(); f.host.reset();
        if (wrong_identity) snapshot.fingerprint.assign(64, '0');
        require(task->supply(snapshot, &error), "send settings snapshot over authenticated IPC");
        require(until([&] { return task->finished(); }, 15s), "handoff reaches a terminal state");
        if (wrong_identity) {
            require(task->poll().code == ElevationCode::Failed, "identity change aborts the replacement process");
            f.start(); auto restored = f.connect();
            require(restored->peer_alive(), "original host can rebind and authenticate after failed takeover");
        } else {
            require(task->poll().code == ElevationCode::Elevated, "child reports same-identity listener ready");
            QuicClientConfig cfg; cfg.host = "127.0.0.1"; cfg.port = f.port;
            cfg.pinned_fingerprint = snapshot.fingerprint; cfg.password = "parity-test-password";
            std::vector<uint8_t> key;
            require(parse_totp_secret(secret, key), "decode test authenticator secret");
            char code[7]{};
            const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            std::snprintf(code, sizeof(code), "%06u", totp_code(key, static_cast<uint64_t>(seconds)));
            cfg.totp = code;
            auto viewer = QuicSession::create_client(cfg, &error);
            require(viewer && viewer->connect(4s).ok(), "SChannel uses original user's cached key after impersonation ends");
            ServerInfo info;
            require(viewer->handshake(info, 4s).ok(), "password plus original user's DPAPI/TOTP authenticate after handoff");
            ClientStats stats;
            require(viewer->finish_client(stats, 3s).ok(), "handed-off session closes cleanly");
            viewer.reset();
        }
    }
    auto cancelled = ElevationHandoff::start(launch, process_is_elevated());
    require(until([&] { return cancelled->poll().code == ElevationCode::Restarting; }, 10s), "child prepared for cancellation");
    cancelled->cancel();
    require(until([&] { return cancelled->finished(); }, 10s) && cancelled->poll().code == ElevationCode::Cancelled,
            "cancellation before commit closes prepared child without binding a port");
}

void clipboard_directions() {
    for (const auto direction : {ClipboardDirection::Both, ClipboardDirection::HostToViewer,
                                 ClipboardDirection::ViewerToHost, ClipboardDirection::Disabled}) {
        Fixture f;
        f.config.settings.clipboard_direction = direction;
        auto revision = std::make_shared<std::atomic<unsigned>>(0);
        auto reads = std::make_shared<std::atomic<unsigned>>(0);
        auto writes = std::make_shared<std::atomic<unsigned>>(0);
        auto file_writes = std::make_shared<std::atomic<unsigned>>(0);
        const auto source = f.root / "copy-source.txt";
        const std::string bytes = "clipboard bytes with browser transfer disabled";
        { std::ofstream out(source); out << bytes; }
        f.config.clipboard_read = [revision, reads](ClipboardContent& item) {
            ++*reads;
            const auto text = "local-" + std::to_string(revision->load());
            item = {}; item.formats.push_back({ClipboardFormat::Text, {text.begin(), text.end()}});
            return true;
        };
        f.config.clipboard_read_files = [revision, source](std::vector<std::string>& paths) {
            if (*revision < 2) return false;
            paths = {source.string()}; return true;
        };
        f.config.clipboard_write = [writes](const ClipboardContent&) { ++*writes; return true; };
        f.config.clipboard_write_files = [file_writes, bytes](const std::vector<std::string>& paths) {
            if (paths.size() != 1) return false;
            std::ifstream in(paths.front(), std::ios::binary);
            if (std::string((std::istreambuf_iterator<char>(in)), {}) != bytes) return false;
            ++*file_writes; return true;
        };
        f.start();
        ServerInfo info;
        auto viewer = f.connect(SessionMode::Desktop, kPermissionAll, {}, kDisplayAuto, &info);
        require(info.clipboard_direction == direction, "host announces its local clipboard direction");
        // A normal browser request still works even with clipboard disabled.
        require(viewer->request_file_list(41, "").ok(), "browser transfer has an independent grant");
        FileListResult listing;
        require(until([&] { return viewer->take_file_list_result(listing); }) && listing.code == FileCode::Ok,
                "clipboard direction does not restrict ordinary directory browsing");
        f.host->set_permissions(kPermissionAll & ~kPermissionFileTransfer);
        require(until([&] { return !(viewer->permissions() & kPermissionFileTransfer); }), "ordinary files revoked");
        require(!viewer->request_file_list(42, "").ok(), "browser stays disabled during clipboard transfer");
        if (clipboard_from_host(direction)) {
            ClipboardContent content;
            // The session opens with one sync of the host's current clipboard.
            require(until([&] { return viewer->take_clipboard_content(content); }) && content.text() == "local-0",
                    "opening clipboard sync carries the current host text");
            require(until([&] { return *reads >= 2; }), "outbound clipboard establishes a baseline");
            *revision = 1;
            require(until([&] { return viewer->take_clipboard_content(content); }) && content.text() == "local-1",
                    "permitted host text arrives after baseline");
            *revision = 2;
            require(until([&] { return viewer->take_clipboard_content(content) && content.find(ClipboardFormat::FileList); }),
                    "host announces copied files with browser permission disabled");
            require(viewer->request_file_download(43, ".chast-clipboard/0").ok(), "clipboard download uses its own direction");
            FileDownloadResult answer;
            require(until([&] { return viewer->take_file_download_result(answer); }) && answer.code == FileCode::Ok,
                    "clipboard download accepted independently of browser transfer");
            FileOffer offer;
            require(until([&] { return viewer->take_file_offer(offer); }) && offer.clipboard,
                    "outgoing clipboard offer retains its permission class");
            require(viewer->send_file_answer(offer.transfer_id, FileCode::Ok, 0).ok(), "accept copied file");
            std::string landed;
            require(until([&] {
                FileChunk chunk;
                if (viewer->receive_file_chunk(chunk, 20ms).ok()) landed.append(reinterpret_cast<char*>(chunk.data.data()), chunk.data.size());
                return landed.size() == bytes.size();
            }) && landed == bytes, "clipboard download bytes arrive intact");
            require(viewer->send_file_result(offer.transfer_id, FileCode::Ok, landed.size()).ok(), "complete copied file");
        } else {
            *revision = 2;
            require(!viewer->request_file_download(43, ".chast-clipboard/0").ok(), "forbidden clipboard download refused");
        }
        const auto text_sent = viewer->send_clipboard(91, "remote text");
        require(text_sent.ok() == clipboard_to_host(direction), "legacy clipboard text obeys direction");
        ClipboardContent content; content.seq = 92;
        content.formats.push_back({ClipboardFormat::Text, {'r','i','c','h'}});
        require(viewer->send_clipboard_content(content).ok() == clipboard_to_host(direction), "rich clipboard obeys direction");
        FileOffer upload; upload.transfer_id = 77; upload.name = "incoming.txt"; upload.clipboard = true;
        upload.size = bytes.size();
        require(sha256(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), upload.sha256), "hash copied file");
        if (clipboard_to_host(direction)) {
            require(until([&] { return *writes > 0; }), "allowed incoming text writes the host clipboard");
            content = {}; content.seq = 93;
            content.formats.push_back({ClipboardFormat::FileList, encode_clipboard_file_list({{upload.name, upload.size, {}}})});
            require(viewer->send_clipboard_content(content).ok(), "announce viewer clipboard files");
            // Rich content uses another stream; wait for staging before the offer.
            std::this_thread::sleep_for(300ms);
            require(viewer->offer_file(upload).ok(), "clipboard upload independent of browser permission");
            FileAnswer answer;
            require(until([&] { return viewer->take_file_answer(answer); }) && answer.code == FileCode::Ok,
                    "host accepts announced clipboard upload");
            require(viewer->send_file_data(upload.transfer_id, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()).ok() &&
                    viewer->finish_file_upload(upload.transfer_id).ok(), "clipboard stream sends and finishes without file grant");
            FileResult result;
            require(until([&] { return viewer->take_file_result(result); }) && result.code == FileCode::Ok &&
                    until([&] { return *file_writes == 1; }), "copied file bytes reach the host clipboard sink");
        } else {
            require(!viewer->offer_file(upload).ok(), "forbidden clipboard file upload refused");
        }
        require(clipboard_from_host(direction) || *reads == 0, "receive-only host never reads its local clipboard");
        require(clipboard_to_host(direction) || *writes == 0, "send-only host never writes peer clipboard data");
        if (direction == ClipboardDirection::Both) {
            // Revoke an active clipboard stream while ordinary files remain
            // granted. The marked stream must not borrow their permission.
            f.host->set_permissions(kPermissionAll);
            require(until([&] { return (viewer->permissions() & kPermissionFileTransfer) != 0; }), "restore independent browser grant");
            upload.transfer_id = 78; upload.name = "revoked-copy.txt";
            content = {}; content.seq = 94;
            content.formats.push_back({ClipboardFormat::FileList, encode_clipboard_file_list({{upload.name, upload.size, {}}})});
            require(viewer->send_clipboard_content(content).ok(), "announce clipboard stream for revocation");
            std::this_thread::sleep_for(300ms);
            require(viewer->offer_file(upload).ok(), "offer clipboard stream for revocation");
            FileAnswer answer;
            require(until([&] { return viewer->take_file_answer(answer); }) && answer.code == FileCode::Ok,
                    "clipboard stream accepted before revocation");
            require(viewer->send_file_data(upload.transfer_id, reinterpret_cast<const uint8_t*>(bytes.data()), 4).ok(),
                    "clipboard transfer starts before revocation");
            f.host->set_permissions(kPermissionAll & ~kPermissionClipboard);
            require(until([&] { return !(viewer->permissions() & kPermissionClipboard); }) &&
                    !viewer->send_file_data(upload.transfer_id, reinterpret_cast<const uint8_t*>(bytes.data()), 4).ok() &&
                    !viewer->finish_file_upload(upload.transfer_id).ok(), "active clipboard stream stops despite ordinary file grant");
            require(viewer->request_file_list(44, "").ok() &&
                    until([&] { return viewer->take_file_list_result(listing); }) && listing.code == FileCode::Ok,
                    "clipboard revocation leaves browser transfer available");
        }
        f.host->set_permissions(kPermissionAll & ~(kPermissionClipboard | kPermissionFileTransfer));
        require(until([&] { return !(viewer->permissions() & kPermissionClipboard); }) &&
                !viewer->send_clipboard(94, "revoked").ok() && !viewer->offer_file(upload).ok(),
                "revoking clipboard closes text and copied-file paths");
        viewer.reset();
    }
}

void finish(std::unique_ptr<QuicSession>& viewer) {
    if (viewer) {
        ClientStats stats;
        require(viewer->finish_client(stats, 3s).ok(), "viewer ends cleanly");
        viewer.reset();
    }
}
void session_power_requests() {
    struct Counts { std::atomic<int> system{0}, display{0}, created{0}; };
    struct Request final : ISessionPowerRequest {
        Request(std::shared_ptr<Counts> counts, bool screen) : counts(std::move(counts)), screen(screen) {
            ++this->counts->system; ++this->counts->created;
            if (screen) ++this->counts->display;
        }
        ~Request() override { if (screen) --counts->display; --counts->system; }
        std::shared_ptr<Counts> counts;
        bool screen;
    };
    auto counts = std::make_shared<Counts>();
    const auto factory = [counts](bool screen, std::string*) {
        return std::make_unique<Request>(counts, screen);
    };
    {
        std::atomic<bool> waiting{false}, refuse{false};
        std::atomic<int> approvals{0};
        Fixture f;
        f.config.service_approval = true;
        f.config.settings.auth_mode = HostAuthMode::Click;
        f.config.power_request_factory = factory;
        f.config.approve_client = [&](const ClientRequest& request) {
            if (++approvals == 1) {
                waiting = true;
                until([&] { return refuse.load(); }, 5s);
                return ClientApproval{false, 0};
            }
            return ClientApproval{true, request.permissions};
        };
        f.start();
        require(counts->created == 0, "idle listener holds no power request");
        auto denied = std::async(std::launch::async, [&] {
            try { auto viewer = f.connect(SessionMode::FileTransfer); return false; }
            catch (const std::exception&) { return true; }
        });
        require(until([&] { return waiting.load(); }) && counts->created == 0,
                "connection awaiting approval cannot hold the host awake");
        refuse = true;
        require(denied.get() && counts->created == 0, "refused connection creates no power request");
        auto desktop = f.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput);
        auto files = f.connect(SessionMode::FileTransfer);
        auto terminal = f.connect(SessionMode::Terminal);
        require(counts->system == 3 && counts->display == 1,
                "view-only desktop keeps display awake; files and terminal keep only system awake");
        finish(desktop);
        require(until([&] { return counts->system == 2 && counts->display == 0; }),
                "desktop exit releases its display request while other sessions stay awake");
        finish(files);
        require(until([&] { return counts->system == 1; }), "one connection cannot release another's power request");
        f.host->stop();
        require(counts->system == 0 && counts->display == 0, "host shutdown releases the last request");
    }
    {
        Fixture f;
        f.config.service_mode = false;
        f.config.settings.max_viewers = 1;
        f.config.power_request_factory = factory;
        f.start();
        for (int i = 0; i < 2; ++i) {
            auto files = f.connect(SessionMode::FileTransfer);
            require(counts->system == 1 && counts->display == 0, "sequential user host acquires per connection");
            finish(files);
            require(until([&] { return counts->system == 0; }), "sequential host releases before next viewer");
        }
    }
    {
        Fixture f;
        f.config.settings.keep_awake = false;
        f.config.power_request_factory = factory;
        const int before = counts->created;
        f.start();
        auto files = f.connect(SessionMode::FileTransfer);
        require(counts->created == before, "disabled local policy creates no power request");
        finish(files);
    }
    {
        Fixture f;
        f.config.power_request_factory = factory;
        f.config.capture_factory = [](const DisplayInfo&, const CaptureConfig&, std::string* error) {
            *error = "power lifetime capture failure";
            return std::unique_ptr<IDxgiCapturer>{};
        };
        f.start();
        const int before = counts->created;
        bool failed = false;
        try { auto viewer = f.connect(); } catch (const std::exception&) { failed = true; }
        require(failed && until([&] { return counts->created > before && counts->system == 0; }),
                "capture failure after admission releases the request");
    }
    {
        std::atomic<int> attempts{0};
        Fixture f;
        f.config.power_request_factory = [&](bool, std::string* error) {
            ++attempts; *error = "power requests unavailable";
            return std::unique_ptr<ISessionPowerRequest>{};
        };
        f.start();
        auto files = f.connect(SessionMode::FileTransfer);
        require(attempts == 1 && files->send_chat("still connected").ok(),
                "power request failure does not abort an authenticated session");
        finish(files);
    }
}
bool keyframe(QuicSession& viewer, std::chrono::milliseconds timeout) {
    return until([&] {
        FrameHeader header;
        std::vector<uint8_t> data;
        return viewer.receive_frame(header, data, 50ms).ok() && header.idr && !data.empty();
    }, timeout);
}
bool codec_update(QuicSession& viewer, VideoCodec codec) {
    // A real viewer consumes old in-flight video while awaiting StreamInfo.
    // Otherwise v52 correctly pauses its delivery window after 500 ms.
    return until([&] {
        ServerInfo info;
        if (viewer.take_stream_update(info) && info.codec == codec) return true;
        FrameHeader frame;
        std::vector<uint8_t> bytes;
        viewer.receive_frame(frame, bytes, 20ms);
        return false;
    });
}
bool audio(QuicSession& viewer, std::chrono::milliseconds timeout = 1s) {
    AudioHeader header;
    std::vector<uint8_t> data;
    return viewer.receive_audio(header, data, timeout).ok() && !data.empty();
}
void drain_audio(QuicSession& viewer) {
    while (audio(viewer, 1ms)) {}
}
void set_policy(QuicSession& viewer, uint32_t keys, uint32_t values) {
    require(viewer.request_remote_config(keys, values).ok(), "send global policy change");
    RemoteConfigState state;
    require(until([&] { return viewer.take_remote_config_state(state); }) &&
            state.code == RemoteConfigCode::Ok && (state.flags & keys) == (values & keys),
            "global policy change acknowledged");
}

void static_desktop_and_followers() {
    Fixture f;
    std::atomic<int> login_calls{0};
    f.config.os_login = [&](const std::string&, std::string*) { ++login_calls; return true; };
    f.start();
    auto publisher = f.connect();
    require(keyframe(*publisher), "publisher receives initial IDR");
    require(audio(*publisher), "publisher receives system audio");
    f.host->set_permissions(kPermissionAll & ~(kPermissionAudio | kPermissionInput));
    require(until([&] { return (publisher->permissions() & (kPermissionAudio | kPermissionInput)) == 0; }),
            "publisher relinquishes audio and control");
    drain_audio(*publisher);
    auto follower = f.connect();
    require(keyframe(*follower), "late follower receives IDR on a completely static desktop");
    require(follower->permissions() & kPermissionInput, "follower acquires available control lease");
    require(audio(*follower), "follower hears audio while publisher is muted");
    require(!audio(*publisher, 120ms), "publisher stays muted");

    require(follower->request_display_follow(kDisplayFollowAll, 101).ok(), "follower requests display follow");
    DisplayFollowState follow;
    require(until([&] { return follower->take_display_follow_state(follow); }) &&
            follow.code == DisplayFollowCode::Ok && follow.request_id == 101, "each subscriber can independently enable display follow with matching id");
    require(follower->request_display_follow(0, 102).ok(), "follower disables display follow");
    require(until([&] { return follower->take_display_follow_state(follow); }) &&
            follow.code == DisplayFollowCode::Ok && follow.flags == 0 && follow.request_id == 102, "disable-follow request completes with matching id");
    require(follower->request_display_modes(99, 103).ok(), "query absent display without touching OS modes");
    DisplayModeList missing_modes;
    require(until([&] { return follower->take_display_modes(missing_modes); }) &&
            missing_modes.display == 99 && missing_modes.request_id == 103 && missing_modes.code == DisplayModeCode::NotFound,
            "production host echoes refused mode-list query id");
    require(follower->request_set_display_mode(99, 800, 600, 60, 104).ok(), "request mode on absent display");
    uint16_t mode_display = 0, mode_width = 0, mode_height = 0, mode_hz = 0;
    uint64_t mode_id = 0;
    DisplayModeCode mode_code;
    std::string mode_reason;
    require(until([&] { return follower->take_display_mode_result(mode_display, mode_width, mode_height, mode_hz,
                mode_code, mode_reason, &mode_id); }) && mode_id == 104 && mode_display == 99 && mode_code == DisplayModeCode::NotFound,
            "production host echoes rejected mode id before any OS change");
    require(follower->request_os_login("test-only-password").ok(), "follower requests OS login");
    OsLoginCode login;
    std::string reason;
    require(until([&] { return follower->take_os_login_result(login, reason); }) &&
            login == OsLoginCode::Ok && login_calls == 1, "follower OS login reaches fake backend and replies");
    require(follower->request_session_list().ok(), "WTS permission survives stream description");
    SessionListResult list;
    require(until([&] { return follower->take_session_list_result(list); }) &&
            list.code == SessionListCode::Ok && list.sessions.size() == 2, "follower receives session list");
    for (const auto& [id, expected] : std::vector<std::pair<uint32_t, SessionSelectCode>>{
            {1, SessionSelectCode::Ok}, {999, SessionSelectCode::NotFound}, {2, SessionSelectCode::Failed}}) {
        require(follower->request_session_select(id).ok(), "follower requests session selection");
        SessionSelectResult selected;
        require(until([&] { return follower->take_session_select_result(selected); }) &&
                selected.code == expected, "follower receives validated session-selection result");
    }

    f.host->set_permissions(kPermissionAll & ~kPermissionAudio);
    require(until([&] { return !(follower->permissions() & kPermissionAudio); }), "mute follower independently");
    drain_audio(*follower);
    require(!audio(*follower, 120ms) && !audio(*publisher, 120ms), "both muted viewers receive no new audio");
    f.host->set_permissions(kPermissionAll);
    require(until([&] { return (follower->permissions() & kPermissionAudio) != 0; }), "restore follower audio grant");
    require(audio(*follower), "restored follower resumes audio");

    FrameHeader frame;
    std::vector<uint8_t> payload;
    while (publisher->receive_frame(frame, payload, 1ms).ok()) {}
    const unsigned before_request = f.media->encodes + f.media->repeats;
    require(publisher->request_keyframe().ok() &&
            until([&] { return f.media->encodes + f.media->repeats > before_request; }) &&
            keyframe(*publisher), "explicit IDR request works without desktop activity");
    // Empty queued frames so the next IDR proves the encoder fallback ran.
    while (publisher->receive_frame(frame, payload, 1ms).ok()) {}
    const unsigned encoded = f.media->encodes;
    f.media->repeat_supported = false;
    require(publisher->request_keyframe().ok() && keyframe(*publisher) && f.media->encodes > encoded,
            "repeat-unsupported encoder imports retained GPU surface");
    const unsigned calls = f.media->encodes + f.media->repeats;
    std::this_thread::sleep_for(160ms);
    // RustDesk static_refresh repeats an idle monitor in a bounded burst
    // (at most 30 fps) so rate control can refine the last picture.
    const unsigned refined = f.media->encodes + f.media->repeats - calls;
    require(refined <= 6, "idle desktop refinement is capped at 30 fps");

    f.media->hold_frames = true;
    f.media->reset_requested = true;
    require(until([&] { return f.media->resets > 0; }), "capture reset observed");
    while (publisher->receive_frame(frame, payload, 1ms).ok()) {}
    require(publisher->request_keyframe().ok(), "request IDR during capture reset");
    require(!publisher->receive_frame(frame, payload, 180ms).ok(), "old desktop is not replayed after reset");
    f.media->hold_frames = false;
    require(keyframe(*publisher), "new desktop frame resumes with IDR");
    finish(publisher);
    require(f.media->audio_sources == 1, "shared audio source survives the original viewer leaving");
    drain_audio(*follower);
    require(audio(*follower), "audio continues after publisher departure");
    finish(follower);
}

void global_policy(bool frozen) {
    Fixture f;
    f.config.settings.allow_permission_change = !frozen;
    f.start();
    auto publisher = f.connect();
    auto follower = f.connect();
    auto files = f.connect(SessionMode::FileTransfer);
    auto terminal = f.connect(SessionMode::Terminal);
    for (auto* viewer : {files.get(), terminal.get()}) {
        require(viewer->request_stream_options({}).ok(), "non-desktop session sends stream options");
        StreamOptionsResult options;
        require(until([&] { return viewer->take_stream_options_result(options); }) &&
                options.code == StreamOptionsCode::Unsupported,
                "non-desktop session receives an explicit stream-options result");
    }
    require(audio(*publisher) && audio(*follower), "both desktop sessions initially receive audio");
    require(follower->request_session_select(2).ok(), "view-only follower may request WTS selection");
    SessionSelectResult selected;
    require(until([&] { return follower->take_session_select_result(selected); }) &&
            selected.code == SessionSelectCode::Busy, "follower cannot bypass control lease");
    constexpr uint32_t keys = kRemoteConfigAudio | kRemoteConfigClipboard |
        kRemoteConfigFileTransfer | kRemoteConfigTerminal;
    constexpr PermissionMask revoked = kPermissionAudio | kPermissionClipboard |
        kPermissionFileTransfer | kPermissionTerminal;
    set_policy(*publisher, keys, 0);
    require(until([&] {
        return ((publisher->permissions() | follower->permissions() |
                 files->permissions() | terminal->permissions()) & revoked) == 0;
    }), frozen ? "global revocation reaches every session despite frozen UI permissions"
               : "global revocation reaches desktop, file and control sessions");
    drain_audio(*publisher);
    drain_audio(*follower);
    require(!audio(*publisher, 100ms) && !audio(*follower, 100ms), "global audio disable gates both recipients");
    require(files->request_file_list(1, "").status() == Status::PermissionDenied,
            "revoked file session cannot browse");
    bool refused = false;
    try { auto unavailable = f.connect(SessionMode::FileTransfer); }
    catch (const std::runtime_error& error) {
        refused = std::string(error.what()).find("permission denied") != std::string::npos;
    }
    require(refused, "new file-only connection is refused while globally disabled");
    auto denied = f.connect();
    require((denied->permissions() & revoked) == 0, "new desktop sessions see disabled security defaults");
    set_policy(*publisher, keys, keys);
    std::this_thread::sleep_for(150ms);
    require(((publisher->permissions() | follower->permissions() | files->permissions() |
              terminal->permissions() | denied->permissions()) & revoked) == 0,
            "reopening global policy never silently regrants existing sessions");
    auto newcomer = f.connect();
    require((newcomer->permissions() & revoked) == revoked && audio(*newcomer),
            "new authenticated session receives re-enabled capabilities and audio");
    require(newcomer->request_remote_config(0, 0).ok(), "follower can query global policy");
    RemoteConfigState state;
    require(until([&] { return newcomer->take_remote_config_state(state); }) &&
            (state.flags & keys) == keys, "follower sees current shared settings");
    finish(newcomer);
    finish(denied);
    finish(terminal);
    finish(files);
    finish(follower);
    finish(publisher);
}

struct LoopbackEcho {
    SOCKET listener = INVALID_SOCKET;
    std::atomic<bool> echoed{false};
    std::atomic<bool> closed{false};
    std::atomic<bool> stopping{false};
    std::thread worker;
    uint16_t port = 0;
    LoopbackEcho() {
        listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        require(listener != INVALID_SOCKET, "create the loopback echo listener");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        require(bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
                "bind the loopback echo listener");
        require(listen(listener, 1) == 0, "listen on the loopback echo port");
        int length = sizeof(addr);
        require(getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &length) == 0,
                "read the loopback echo port");
        port = ntohs(addr.sin_port);
        worker = std::thread([this] {
            SOCKET client = INVALID_SOCKET;
            char buffer[256];
            while (!stopping.load()) {
                fd_set ready;
                FD_ZERO(&ready);
                FD_SET(client == INVALID_SOCKET ? listener : client, &ready);
                timeval wait{0, 100000};
                const int signalled = select(0, &ready, nullptr, nullptr, &wait);
                if (signalled <= 0) {
                    continue;
                }
                if (client == INVALID_SOCKET) {
                    client = accept(listener, nullptr, nullptr);
                    continue;
                }
                const int got = recv(client, buffer, sizeof(buffer), 0);
                if (got <= 0) {
                    closed.store(true);
                    break;
                }
                if (send(client, buffer, got, 0) == got) {
                    echoed.store(true);
                }
            }
            if (client != INVALID_SOCKET) {
                closesocket(client);
            }
        });
    }
    ~LoopbackEcho() {
        stopping.store(true);
        if (worker.joinable()) worker.join();
        if (listener != INVALID_SOCKET) closesocket(listener);
    }
};

void running_services_revocation() {
    LoopbackEcho echo;
    Fixture f;
    f.config.settings.allow_port_forward = true;
    std::mutex log_mutex;
    std::vector<std::string> logs;
    f.config.log = [&](const std::string& line) {
        std::lock_guard<std::mutex> lock(log_mutex);
        logs.push_back(line);
    };
    f.start();
    auto viewer = f.connect();
    require((viewer->permissions() & (kPermissionPortForward | kPermissionTerminal)) ==
                (kPermissionPortForward | kPermissionTerminal),
            "desktop session receives forwarding and console grants");

    require(viewer->request_port_forward(1, "127.0.0.1", echo.port).ok(),
            "register a loopback forwarding target");
    PortForwardResult forward_result;
    require(until([&] { return viewer->take_port_forward_result(forward_result); }) &&
            forward_result.code == PortForwardCode::Ok, "the host approves the target");
    PortForwardHandle handle = 0;
    require(viewer->open_port_forward_connection(1, 7, handle).ok(),
            "open one forwarded connection");
    require(viewer->wait_port_forward_connection(handle, 4s).ok(),
            "the host dials the loopback service");
    const char ping[] = "ping";
    require(viewer->send_port_forward_data(handle,
                reinterpret_cast<const uint8_t*>(ping), sizeof(ping) - 1, 1s).ok(),
            "bytes enter the host relay");
    std::vector<uint8_t> chunk;
    require(until([&] {
        const Error received =
            viewer->receive_port_forward_data(handle, chunk, 100ms);
        return received.ok() &&
               std::string(chunk.begin(), chunk.end()) == "ping";
    }, 4s) && echo.echoed.load(), "the loopback service echoes through the host");

    require(viewer->request_terminal(1, 80, 24).ok(), "request a console");
    TerminalResult terminal;
    require(until([&] { return viewer->take_terminal_result(terminal); }) &&
            terminal.code == TerminalCode::Ok, "the host starts the console");
    require(viewer->open_terminal_input(1).ok(), "open the console uplink");
    const std::string command = "echo chast-revocation\r\n";
    require(viewer->send_terminal_input(1,
                reinterpret_cast<const uint8_t*>(command.data()), command.size(), 1s).ok(),
            "type into the console");
    bool printed = false;
    require(until([&] {
        std::vector<uint8_t> output;
        bool ended = false;
        while (viewer->take_terminal_output(1, output, ended)) {
            if (std::string(output.begin(), output.end())
                    .find("chast-revocation") != std::string::npos) {
                printed = true;
            }
        }
        return printed;
    }, 6s), "the console echoes the command");

    f.host->set_permissions(kPermissionAll &
                            ~(kPermissionPortForward | kPermissionTerminal));
    require(until([&] {
        return (viewer->permissions() & (kPermissionPortForward | kPermissionTerminal)) == 0;
    }), "revocation reaches the viewer as a capability update");
    require(until([&] {
        return !viewer->send_port_forward_data(handle,
                   reinterpret_cast<const uint8_t*>(ping), sizeof(ping) - 1, 100ms).ok();
    }), "the revoked forward refuses new bytes");
    require(until([&] {
        return !viewer->send_terminal_input(1,
                   reinterpret_cast<const uint8_t*>(command.data()), command.size(), 100ms).ok();
    }), "the revoked console refuses new keystrokes");
    require(until([&] { return echo.closed.load(); }, 4s),
            "the host relay closes the forwarded TCP socket");
    require(until([&] {
        std::lock_guard<std::mutex> lock(log_mutex);
        for (const std::string& line : logs) {
            if (line.find("terminal access was revoked") != std::string::npos) {
                return true;
            }
        }
        return false;
    }, 4s), "the host relay tears the console and its child down");
    finish(viewer);
}

void pending_approval() {
    Fixture f;
    f.config.service_mode = false;
    f.config.settings.auth_mode = HostAuthMode::Click;
    std::atomic<bool> waiting{false}, release{false};
    f.config.approve_client = [&](const ClientRequest& request) {
        if (request.hello.audit_ref == "bbbbbbbb") {
            waiting = true;
            until([&] { return release.load(); }, 6s);
        }
        return ClientApproval{true, request.permissions};
    };
    f.start();
    auto publisher = f.connect();
    auto pending = std::async(std::launch::async, [&] {
        return f.connect(SessionMode::Desktop, kPermissionAll, "bbbbbbbb");
    });
    require(until([&] { return waiting.load(); }), "second connection waits for approval");
    set_policy(*publisher, kRemoteConfigClipboard, 0);
    set_policy(*publisher, kRemoteConfigClipboard, kRemoteConfigClipboard);
    release = true;
    auto viewer = pending.get();
    require((viewer->permissions() & kPermissionClipboard) == 0,
            "off/on during approval cannot resurrect the pending permission grant");
    auto fresh = f.connect();
    require(fresh->permissions() & kPermissionClipboard, "fresh approval uses current policy defaults");
    finish(fresh);
    finish(viewer);
    finish(publisher);
}

void publisher_only_audio() {
    Fixture f;
    f.start();
    auto publisher = f.connect();
    auto follower = f.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionAudio);
    require(audio(*publisher), "publisher audio is independent of a muted follower");
    require(!audio(*follower, 120ms), "follower denied at admission receives no audio");
    finish(follower);
    finish(publisher);
}

void late_audio_source() {
    Fixture f;
    f.config.settings.allow_audio = false;
    f.start();
    auto publisher = f.connect();
    require(f.media->audio_sources == 0, "disabled policy opens no audio source");
    set_policy(*publisher, kRemoteConfigAudio, kRemoteConfigAudio);
    auto follower = f.connect();
    require(until([&] { return (follower->permissions() & kPermissionAudio) != 0; }) && audio(*follower),
            "enabling audio opens source and stream for a new authorized viewer");
    require(!audio(*publisher, 100ms), "enabling source does not grant audio to the old viewer");
    finish(follower);
    finish(publisher);
}

void desktop_switch_during_admission() {
    Fixture f;
    std::atomic<unsigned> follows{0};
    f.config.follow_desktop = [&](std::string*, bool* switched) {
        // Both the connection and the GPU service attach their own thread.
        // Simulate a switch on the connection's first explicit desktop poll.
        if (switched) *switched = ++follows == 1;
        return true;
    };
    f.start();
    auto viewer = f.connect();
    require(keyframe(*viewer) && f.media->resets > 0,
            "desktop switch during admission waits for rebuilt capture and encoder");
    finish(viewer);
}

// An IDR is the largest picture the encoder produces, so a viewer that keeps
// asking for one must not be answered on every request: requests inside the
// one-second window merge into a single deferred keyframe.
void viewer_keyframe_requests_are_bounded() {
    Fixture f;
    f.start();
    auto viewer = f.connect();
    require(keyframe(*viewer), "viewer receives its first keyframe");
    unsigned requests = 0, idrs = 0;
    auto next_request = std::chrono::steady_clock::now();
    const auto end = std::chrono::steady_clock::now() + 2300ms;
    while (std::chrono::steady_clock::now() < end) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_request) {
            require(viewer->request_keyframe().ok(), "viewer repeats its keyframe request");
            ++requests;
            next_request = now + 100ms;
        }
        FrameHeader header;
        std::vector<uint8_t> data;
        if (viewer->receive_frame(header, data, 10ms).ok() && header.idr) ++idrs;
    }
    require(requests >= 20, "the viewer really asked frame after frame");
    require(idrs >= 1 && idrs <= 3,
            "a request flood is answered at most once per keyframe window");
    finish(viewer);
}

struct TwoDisplays {
    Fixture fixture;
    std::shared_ptr<host_test::MediaState> left = fixture.media;
    std::shared_ptr<host_test::MediaState> right = std::make_shared<host_test::MediaState>();
    std::atomic<bool> refuse_right{false};
    std::atomic<bool> reversed{false};
    std::atomic<bool> reorder_when_opening_right{false};
    std::atomic<bool> remove_left{false}, remove_right{false};
    std::atomic<int> right_origin{640};
    std::atomic<unsigned> right_height{480}, right_rotation{0}, right_adapter{0};
    explicit TwoDisplays(VideoCodec codec = VideoCodec::H264, bool adaptive = false) {
        fixture.config.settings.codec = codec;
        fixture.config.adaptive_bitrate = adaptive;
        fixture.config.displays = [this] {
            auto a = host_test::display();
            auto b = a;
            b.device_name = L"test-display-2";
            b.primary = false;
            b.width = 800;
            b.height = right_height;
            b.rotation_degrees = right_rotation;
            b.adapter_luid.LowPart = right_adapter;
            const int origin = right_origin;
            b.rect = {origin, 0, origin + 800, static_cast<LONG>(b.height)};
            left->set_display(a); right->set_display(b);
            if (remove_left && remove_right) return std::vector<DisplayInfo>{};
            if (remove_left) return std::vector<DisplayInfo>{b};
            if (remove_right) return std::vector<DisplayInfo>{a};
            return reversed ? std::vector<DisplayInfo>{b, a} : std::vector<DisplayInfo>{a, b};
        };
        fixture.config.capture_factory = [this](const DisplayInfo& display,
                const CaptureConfig&, std::string* error) -> std::unique_ptr<IDxgiCapturer> {
            if (display.width == 800 && reorder_when_opening_right.exchange(false))
                reversed = !reversed.load();
            if (display.width == 800 && refuse_right) {
                *error = "simulated disconnected output";
                return nullptr;
            }
            return std::make_unique<host_test::Capture>(display.width == 800 ? right : left, display);
        };
        fixture.config.cursor_sampler = [this](const DisplayInfo& display, CursorInfo& cursor) {
            const auto state = display.width == 800 ? right : left;
            std::lock_guard lock(state->cursor_mutex); cursor = state->pointer; return true;
        };
        fixture.config.encoder_factory = [this](ID3D11Device*, const EncoderConfig& cfg, std::string*) {
            return std::make_unique<host_test::Encoder>(cfg.width == 800 ? right : left, cfg);
        };
        fixture.start();
    }
    ~TwoDisplays() { fixture.host->stop(); }
};

bool picture(QuicSession& viewer, uint16_t width) {
    return until([&] {
        FrameHeader header;
        std::vector<uint8_t> data;
        return viewer.receive_frame(header, data, 50ms).ok() && header.idr &&
            header.width == width && data.size() == 6 && data.back() == width / 16;
    });
}
void switch_to(QuicSession& viewer, uint16_t target, DisplaySwitchCode expected) {
    static uint64_t next_request = 0;
    const auto request_id = ++next_request;
    require(viewer.request_display_switch(target, request_id).ok(), "send independent display selection");
    uint16_t returned = kDisplayAuto;
    DisplaySwitchCode result{};
    std::string reason;
    uint64_t result_id = 0;
    require(until([&] { return viewer.take_display_switch_result(returned, result, reason, &result_id); }) &&
            returned == target && result == expected && result_id == request_id,
            "display selection returns matching request id and expected result");
}

CaptureDisplaysResult subscriptions(QuicSession& viewer, CaptureDisplaysRequest request,
                                    DisplaySwitchCode expected = DisplaySwitchCode::Ok) {
    static uint32_t sequence = 0;
    request.request_id = ++sequence;
    require(viewer.request_capture_displays(request).ok(), "send production display subscription request");
    CaptureDisplaysResult result;
    require(until([&] { return viewer.take_capture_displays_result(result) && result.request_id == request.request_id; }) &&
            result.code == expected, "production host answers subscription operation");
    return result;
}
void subscription_pictures(QuicSession& viewer, const CaptureDisplaysResult& result,
                           std::optional<VideoCodec> codec = {}) {
    std::map<uint32_t, uint16_t> waiting;
    for (const auto& stream : result.streams) {
        waiting.emplace(stream.stream_id, stream.info.width);
        require(viewer.request_display_keyframe(stream.stream_id).ok(), "request subscribed display keyframe");
    }
    require(until([&] {
        FrameHeader header;
        std::vector<uint8_t> payload;
        if (viewer.receive_frame(header, payload, 20ms).ok()) {
            auto found = waiting.find(header.stream_id);
            if (found != waiting.end() && header.idr && (!codec || header.codec == *codec) &&
                header.width == found->second && payload.size() == 6 && payload.back() == found->second / 16)
                waiting.erase(found);
        }
        return waiting.empty();
    }), "every subscribed stream sends its own static picture and keyframe");
}
void multiple_displays_one_connection() {
    TwoDisplays f;
    auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0);
    require(picture(*viewer, 640), "initial desktop stream works before multi-display activation");
    auto both = subscriptions(*viewer, {0, {1, 1, 99}, {}, {}});
    require(both.streams.size() == 2 && both.streams[0].stream_id != both.streams[1].stream_id,
            "one view-only connection subscribes two distinct displays");
    subscription_pictures(*viewer, both);
    require(f.left->capture_created == 1 && f.right->capture_created == 1 &&
            f.left->encoder_created == 1 && f.right->encoder_created == 1,
            "multi-display connection creates exactly one pipeline per display");
    StreamOptions quality;
    quality.codec = StreamCodecPreference::H264;
    quality.max_fps = 10;
    require(viewer->request_stream_options(quality).ok(), "set common FPS for two static display streams");
    StreamOptionsResult quality_result;
    require(until([&] { return viewer->take_stream_options_result(quality_result); }) && quality_result.code == StreamOptionsCode::Ok,
            "multi-display quality preference is accepted");
    std::set<uint32_t> rate_updates;
    require(until([&] {
        DisplayStreamInfo info;
        while (viewer->take_display_stream_update(info))
            if (info.info.framerate == 10) rate_updates.insert(info.stream_id);
        return rate_updates.size() == 2;
    }), "both static displays announce their shared FPS without waiting for desktop motion");
    const auto left_id = both.streams[0].stream_id, right_id = both.streams[1].stream_id;
    auto other = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0);
    require(picture(*other, 640) && f.left->capture_created == 1,
            "another connection shares a multi-stream viewer's display service");
    auto retained = subscriptions(*viewer, {0, {}, {1}, {}});
    require(retained.streams.size() == 1 && retained.streams[0].stream_id == right_id,
            "sub keeps the listed stream without changing its ID");
    subscription_pictures(*viewer, retained);
    require(other->request_keyframe().ok() && picture(*other, 640) && f.left->capture_destroyed == 0,
            "removing one subscription leaves another connection's picture intact");
    both = subscriptions(*viewer, {0, {0}, {}, {}});
    require(both.streams.size() == 2 && both.streams[0].stream_id != left_id &&
            both.streams[1].stream_id != left_id, "re-added display gets a fresh connection stream ID");
    subscription_pictures(*viewer, both);
    f.right->reset_requested = true;
    subscription_pictures(*viewer, both);
    require(f.right->resets == 1 && f.left->capture_created == 1 && f.right->capture_created == 1,
            "one display reset preserves both subscriptions and capture ownership");

    const std::string contents = "file upload survives a connection with zero desktop subscriptions";
    FileOffer offer;
    offer.transfer_id = 93; offer.name = "empty-video.txt"; offer.size = contents.size();
    require(sha256(reinterpret_cast<const uint8_t*>(contents.data()), contents.size(), offer.sha256), "hash empty-video upload");
    require(viewer->offer_file(offer).ok(), "start upload before unsubscribing all video");
    FileAnswer answer;
    require(until([&] { return viewer->take_file_answer(answer); }) && answer.code == FileCode::Ok, "accept empty-video upload");
    const auto split = contents.size() / 2;
    require(viewer->send_file_data(offer.transfer_id, reinterpret_cast<const uint8_t*>(contents.data()), split).ok(),
            "send upload prefix with video active");
    auto empty = subscriptions(*viewer, {});
    require(empty.streams.empty(), "empty set stops every video subscription");
    require(until([&] { return f.right->capture_destroyed == 1; }) && f.left->capture_destroyed == 0,
            "zero subscriptions release unused pipelines while another connection retains its source");
    FrameHeader header; std::vector<uint8_t> payload;
    while (viewer->receive_frame(header, payload, 10ms).ok()) {}
    require(!viewer->receive_frame(header, payload, 100ms).ok() && viewer->peer_alive(),
            "zero subscriptions send no further video and keep the connection open");
    require(audio(*viewer), "system audio continues with no video subscriptions");
    require(viewer->send_file_data(offer.transfer_id, reinterpret_cast<const uint8_t*>(contents.data() + split),
            contents.size() - split).ok() && viewer->finish_file_upload(offer.transfer_id).ok(),
            "complete upload while video is unsubscribed");
    FileResult file;
    require(until([&] { return viewer->take_file_result(file); }) && file.code == FileCode::Ok,
            "upload session and digest survive empty video selection");
    std::ifstream saved(f.fixture.root / offer.name, std::ios::binary);
    const std::string landed((std::istreambuf_iterator<char>(saved)), {});
    require(landed == contents, "uploaded bytes remain correct across empty video selection");
    saved.close();
    StreamOptions options;
    options.codec = StreamCodecPreference::Hevc;
    require(viewer->request_stream_options(options).ok(), "change encoding vote while video is unsubscribed");
    StreamOptionsResult option_result;
    require(until([&] { return viewer->take_stream_options_result(option_result); }) && option_result.code == StreamOptionsCode::Ok,
            "empty video selection still accepts stream preferences");
    both = subscriptions(*viewer, {0, {}, {}, {0, 1}});
    require(both.streams.size() == 2, "set reopens both sources within the same connection");
    subscription_pictures(*viewer, both, VideoCodec::Hevc);
    finish(viewer);
    require(other->request_keyframe().ok() && picture(*other, 640), "multi-stream viewer exit leaves another viewer usable");
    finish(other);
    require(until([&] { return f.left->capture_created == f.left->capture_destroyed &&
                             f.right->capture_created == f.right->capture_destroyed; }) &&
            f.left->wrong_thread == 0 && f.right->wrong_thread == 0,
            "all multi-stream GPU resources release on their owning workers");
}
void multiple_display_topology() {
    TwoDisplays f;
    auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0);
    auto both = subscriptions(*viewer, {0, {}, {}, {0, 1}});
    subscription_pictures(*viewer, both);
    std::map<uint16_t, uint32_t> ids;
    for (const auto& stream : both.streams) ids[stream.display_index] = stream.stream_id;
    auto updated = [&](auto predicate) {
        CaptureDisplaysResult result;
        require(until([&] {
            while (viewer->take_capture_displays_result(result)) if (predicate(result)) return true;
            FrameHeader h; std::vector<uint8_t> data; viewer->receive_frame(h, data, 10ms);
            return false;
        }, 5s), "host publishes topology subscription update without a selection request");
        return result;
    };
    f.reversed = true;
    auto reversed = updated([&](const auto& result) {
        if (result.streams.size() != 2) return false;
        for (const auto& stream : result.streams)
            if (stream.stream_id == ids[0] && stream.display_index == 1) return true;
        return false;
    });
    subscription_pictures(*viewer, reversed);
    require(f.left->resets == 0 && f.right->resets == 0,
            "index reorder preserves existing capture and encoder resources");
    auto observer = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0);
    auto observed = subscriptions(*observer, {0, {}, {}, {0}});
    subscription_pictures(*observer, observed);
    f.right_origin = -800;
    auto moved = updated([&](const auto& result) {
        for (const auto& stream : result.streams)
            if (stream.stream_id == ids[1] && stream.info.origin_x == -800) return true;
        return false;
    });
    subscription_pictures(*viewer, moved);
    require(until([&] {
        DisplayStreamInfo info;
        while (observer->take_display_stream_update(info)) if (info.info.origin_x == -800) return true;
        CaptureDisplaysResult result;
        while (observer->take_capture_displays_result(result))
            for (const auto& stream : result.streams) if (stream.info.origin_x == -800) return true;
        FrameHeader h; std::vector<uint8_t> data; observer->receive_frame(h, data, 10ms);
        return false;
    }), "every observer receives the new origin for its selected display");
    require(f.right->resets == 1 && f.left->resets == 0,
            "layout geometry rebuild is shared once and leaves the other source intact");
    f.right_height = 600;
    f.right_rotation = 90;
    auto resized = updated([&](const auto& result) {
        for (const auto& stream : result.streams)
            if (stream.stream_id == ids[1] && stream.info.displays[0].rotation_degrees == 90) return true;
        return false;
    });
    subscription_pictures(*viewer, resized);
    const auto matches_size = [&](const DisplayStreamInfo& info) {
        return info.stream_id == ids[1] && info.info.height == 600 && info.info.source_height == 600;
    };
    // A complete topology result supersedes any earlier incremental metadata.
    bool resized_info = std::any_of(resized.streams.begin(), resized.streams.end(), matches_size);
    bool resized_frame = false;
    require(viewer->request_display_keyframe(ids[1]).ok(), "request resized display keyframe");
    require(until([&] {
        DisplayStreamInfo info;
        while (viewer->take_display_stream_update(info))
            resized_info = matches_size(info) || resized_info;
        CaptureDisplaysResult result;
        while (viewer->take_capture_displays_result(result))
            resized_info = std::any_of(result.streams.begin(), result.streams.end(), matches_size) || resized_info;
        FrameHeader h; std::vector<uint8_t> data;
        if (viewer->receive_frame(h, data, 10ms).ok() && h.stream_id == ids[1] && h.idr && h.height == 600)
            resized_frame = true;
        return resized_info && resized_frame;
    }), "resize and rotation announce new dimensions on the original stream");
    require(f.right->resets == 2 && f.left->resets == 0,
            "resize and rotation rebuild only the affected shared source");
    f.remove_left = true;
    auto retained = updated([&](const auto& result) {
        return result.streams.size() == 1 && result.streams[0].stream_id == ids[1] &&
            result.streams[0].display_index == 0;
    });
    subscription_pictures(*viewer, retained);
    require(until([&] { return f.left->capture_destroyed == 1; }) && viewer->peer_alive(),
            "unplugged source is retired instead of aliasing the surviving index zero");
    f.remove_right = true;
    updated([](const auto& result) { return result.streams.empty(); });
    require(viewer->peer_alive() && audio(*viewer), "all outputs disappearing keeps session services alive");
    f.remove_right = false;
    auto restored = updated([&](const auto& result) {
        return result.streams.size() == 1 && result.streams[0].display_index == 0 &&
            result.streams[0].stream_id != ids[1];
    });
    subscription_pictures(*viewer, restored);
    require(viewer->peer_alive(), "a surviving primary display resumes after total unplug");
    subscriptions(*viewer, {});
    f.remove_left = false;
    updated([](const auto& result) { return result.streams.empty(); });
    ServerInfo list;
    require(until([&] { return viewer->take_stream_update(list) && list.displays.size() == 2; }),
            "empty subscription still receives newly available displays");
    FrameHeader h; std::vector<uint8_t> bytes;
    while (viewer->receive_frame(h, bytes, 10ms).ok()) {}
    require(!viewer->receive_frame(h, bytes, 100ms).ok(), "explicit empty set does not auto-subscribe after hotplug");
    auto again = subscriptions(*viewer, {0, {}, {}, {0, 1}});
    subscription_pictures(*viewer, again);
    finish(observer);
    std::map<uint16_t, uint32_t> new_ids;
    for (const auto& stream : again.streams) new_ids[stream.display_index] = stream.stream_id;
    f.right_adapter = 1;
    auto replaced = updated([&](const auto& result) {
        return result.streams.size() == 1 && result.streams[0].stream_id == new_ids[1];
    });
    subscription_pictures(*viewer, replaced);
    auto readded = subscriptions(*viewer, {0, {0}, {}, {}});
    require(readded.streams.size() == 2 &&
            std::none_of(readded.streams.begin(), readded.streams.end(), [&](const auto& stream) {
                return stream.stream_id == new_ids[0];
            }), "same display name on a replacement adapter gets a fresh stream identity");
    subscription_pictures(*viewer, readded);
    finish(viewer);
}

// Real HostServer + mode ownership code, with only OS mode/media endpoints replaced.
struct TopologyResultState {
    std::atomic<bool> reject{false}, skipped{false}, armed{false}, changed{false}, confirmed{false};
    std::atomic<unsigned> arms{0}, attempts{0}, destroyed{0};
};
DisplayCleanupStatus pending_display_result(HostServer& host, uint64_t connection, const char* resource) {
    for (const auto& entry : host.resource_cleanup()) if (entry.connection_id == connection) {
        for (const auto& result : entry.displays) if (result.resource == resource) return result;
    }
    return {};
}
class HostTopologyBackend final : public DisplayPrivacyBackend {
public:
    explicit HostTopologyBackend(std::shared_ptr<TopologyResultState> state) : state_(std::move(state)) {}
    ~HostTopologyBackend() override { ++state_->destroyed; }
    bool arm(std::string*) override { ++state_->arms; state_->armed = true; return true; }
    bool prepare(std::wstring* device, std::string*) override { *device = L"memory-monitor"; return true; }
    bool isolate(std::string*) override { state_->changed = true; return true; }
    bool configure(uint32_t, std::vector<std::wstring>* monitors, std::string*) override {
        state_->changed = true; monitors->clear(); return true;
    }
    bool restore(std::string* error) override {
        ++state_->attempts;
        if (state_->reject) { result_ = DisplayTopologyRestore::Failed; if (error) *error = "memory topology driver refuses restore"; return false; }
        result_ = !state_->changed ? DisplayTopologyRestore::Unchanged :
            state_->skipped ? DisplayTopologyRestore::Skipped : DisplayTopologyRestore::Restored;
        state_->armed = false;
        return true;
    }
    bool poll_restore(std::string*) override {
        if (!state_->confirmed) return false;
        result_ = state_->skipped ? DisplayTopologyRestore::Skipped : DisplayTopologyRestore::Restored;
        state_->armed = false;
        return true;
    }
    bool intact(std::string*) override { return state_->armed; }
    DisplayTopologyRestore restore_result() const override { return result_; }
private:
    std::shared_ptr<TopologyResultState> state_;
    DisplayTopologyRestore result_ = DisplayTopologyRestore::Unchanged;
};
void host_topology_results(bool privacy, bool skipped, bool depart, bool stop_listener = false) {
    std::printf("  topology: %s / %s / %s\n", privacy ? "privacy" : "managed",
                skipped ? "skipped" : "restored", stop_listener ? "shutdown" : depart ? "departed" : "explicit");
    Fixture f;
    auto state = std::make_shared<TopologyResultState>();
    f.config.settings.allow_privacy_mode = true;
    f.config.settings.privacy_mode_impl = "virtual_display";
    f.config.display_management_factory = [state](const std::wstring&) { return std::make_unique<HostTopologyBackend>(state); };
    f.config.display_privacy_factory = [state](const std::string&, const std::wstring&) { return std::make_unique<HostTopologyBackend>(state); };
    f.config.display_outputs = [](std::vector<VirtualDisplayOutput>& outputs, std::string*) { outputs.clear(); return true; };
    f.config.display_device = [](const std::wstring&) { return L"test-display"; };
    f.config.virtual_display_status = [] {
        VirtualDisplayStatus status; status.state = VirtualDisplayState::Installed; return status;
    };
    f.start();
    auto owner = f.connect();
    require(picture(*owner, 640), "topology owner has a working memory-backed picture");
    const auto owner_id = f.host->status().connection_id;
    if (privacy) {
        require(owner->set_privacy_mode(true).ok(), "request memory virtual-display privacy over production QUIC");
        bool enabled = false; PrivacyModeCode code; std::string reason;
        require(until([&] { return owner->take_privacy_mode_state(enabled, code, reason); }, 8s) &&
                enabled && code == PrivacyModeCode::Ok, "production privacy path arms tracked recovery and rebuilds capture");
    } else {
        require(owner->request_display_control({DisplayControlAction::SetCount, 1, 0}).ok(), "request memory managed topology over production QUIC");
        DisplayControlState answer;
        require(until([&] { return owner->take_display_control_state(answer); }, 8s) && answer.code == DisplayControlCode::Ok && answer.managed,
                "production management path arms tracked recovery and rebuilds capture");
    }
    require(state->arms == 1 && f.host->status().display_recovery.topology_pending == 0,
            "active layout is not mislabeled as failed recovery");
    state->skipped = skipped;
    if (depart) {
        state->reject = true;
        auto stopped = stop_listener ? std::async(std::launch::async, [&] { f.host->stop(); }) : std::future<void>{};
        finish(owner);
        require(until([&] { return f.host->viewers().empty() && f.host->status().display_recovery.topology_pending == 1; }, 5s),
                "listener retains failed topology after the owner exits");
        require(state->destroyed == 0, "pending topology backend survives its connection");
        const auto cleanup = pending_display_result(*f.host, owner_id, "display_topology");
        require(cleanup.observed && cleanup.owner_released && cleanup.restoration_required &&
                !cleanup.complete() && !cleanup.error.empty(),
                "the departed connection retains its independent topology cleanup obligation");
        if (stop_listener) {
            require(stopped.wait_for(4s) == std::future_status::ready, "shutdown has a bounded topology retry scheduling budget");
            stopped.get();
            const auto pending = f.host->status().display_recovery;
            require(!f.host->running() && pending.topology_pending == 1 &&
                    !pending.topology_reason.empty() && pending.topology_restored == 0 && pending.topology_skipped == 0,
                    "stopped listener retains the failed recovery without inventing completion");
            const auto attempts = state->attempts.load();
            state->confirmed = true;
            const auto completed = f.host->status().display_recovery;
            require(completed.topology_pending == 0 && completed.topology_reason.empty() &&
                    completed.topology_restored == (skipped ? 0u : 1u) && completed.topology_skipped == (skipped ? 1u : 0u),
                    "stopped listener collects only the confirmed guardian outcome");
            require(state->attempts == attempts && state->destroyed == 1,
                    "status collection releases the departed backend without invoking a display write");
            require(!pending_display_result(*f.host, owner_id, "display_topology").observed,
                    "confirmed guardian completion clears the stopped connection's topology obligation");
        } else {
            auto observer = f.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput & ~kPermissionPrivacyMode);
            require(picture(*observer, 640), "view-only observer streams while topology recovery is pending");
            DisplayRecoveryState observed;
            require(until([&] { return observer->take_display_recovery_state(observed) && observed.topology_pending == 1; }) &&
                    !observed.topology_reason.empty() && observed.pending == 0,
                    "view-only connection receives distinct topology failure over QUIC");
            state->reject = false;
            require(until([&] { return observer->take_display_recovery_state(observed) && observed.topology_pending == 0; }, 5s) &&
                    observed.topology_restored == (skipped ? 0u : 1u) && observed.topology_skipped == (skipped ? 1u : 0u) &&
                    observed.topology_reason.empty() && observed.restored == 0 && observed.skipped == 0,
                    "another connection observes exactly one topology outcome without changing mode counters");
            require(until([&] { return state->destroyed == 1; }), "completed departed topology releases its backend");
            require(!pending_display_result(*f.host, owner_id, "display_topology").observed,
                    "another viewer's successful cleanup does not stand in for the old topology result");
            finish(observer);
        }
    } else {
        if (privacy) {
            require(owner->set_privacy_mode(false).ok(), "request explicit privacy restore");
            bool enabled; PrivacyModeCode code; std::string reason;
            require(until([&] { return owner->take_privacy_mode_state(enabled, code, reason); }, 8s) &&
                    !enabled && code == PrivacyModeCode::Ok && (skipped == !reason.empty()), "privacy reply retains the outcome explanation");
        } else {
            require(owner->request_display_control({DisplayControlAction::Restore, 0, 0}).ok(), "request explicit managed layout restore");
            DisplayControlState answer;
            require(until([&] { return owner->take_display_control_state(answer); }, 8s) && answer.code == DisplayControlCode::Ok &&
                    !answer.managed && (skipped == !answer.reason.empty()), "management reply retains the outcome explanation");
        }
        DisplayRecoveryState observed;
        require(until([&] { return owner->take_display_recovery_state(observed) && (observed.topology_restored || observed.topology_skipped); }) &&
                observed.topology_restored == (skipped ? 0u : 1u) && observed.topology_skipped == (skipped ? 1u : 0u) && observed.topology_pending == 0,
                "active owner receives the same listener-wide topology outcome");
        finish(owner);
    }
    const auto final = f.host->status().display_recovery;
    require(final.topology_restored == (skipped ? 0u : 1u) && final.topology_skipped == (skipped ? 1u : 0u) && final.topology_pending == 0,
            "teardown and repeated status polling never double-count topology completion");
    if (!depart) require(until([&] {
        const auto stats = f.host->status().stats;
        return stats.display_cleanup_observed && std::any_of(stats.display_cleanup.begin(), stats.display_cleanup.end(),
            [&](const auto& result) { return result.resource == "display_topology" && result.complete() &&
                result.outcome == (skipped ? DisplayCleanupOutcome::PreservedExternal : DisplayCleanupOutcome::Restored); });
    }), "ended session statistics distinguish restored topology from preserved external layout");
}
void host_topology_suite() {
    for (bool privacy : {false, true}) for (bool skipped : {false, true}) {
        for (bool departed : {false, true}) host_topology_results(privacy, skipped, departed);
        host_topology_results(privacy, skipped, true, true);
    }
}

struct HostModeBackend final : IDisplayModeBackend {
    std::mutex mutex;
    std::vector<DisplayInfo> outputs;
    std::vector<DEVMODEW> current;
    std::vector<std::shared_ptr<host_test::MediaState>> media;
    std::atomic<unsigned> writes{0}, restore_attempts{0};
    std::atomic<bool> reject_apply{false}, reject_restore{false}, fail_readback{false};
    std::atomic<bool> fail_capture_in_new_mode{false}, replace_right_on_restore{false};
    std::function<void()> restore_hook;
    bool fail_query_once = false;
    explicit HostModeBackend(std::shared_ptr<host_test::MediaState> left,
                             std::shared_ptr<host_test::MediaState> right) : media{left, right} {
        for (int i = 0; i < 2; ++i) {
            auto display = host_test::display();
            display.device_name = i ? L"test-display-2" : L"test-display";
            display.width = i ? 800 : 640; display.height = i ? 600 : 480;
            display.rect = {i ? 1600 : 0, 0, i ? 2400 : 640, static_cast<LONG>(display.height)};
            display.adapter_luid = {static_cast<DWORD>(i + 1), 1}; display.primary = i == 0;
            outputs.push_back(display);
            DEVMODEW mode{}; mode.dmSize = sizeof(mode);
            mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY |
                DM_POSITION | DM_DISPLAYORIENTATION | DM_BITSPERPEL;
            mode.dmPelsWidth = display.width; mode.dmPelsHeight = display.height;
            mode.dmBitsPerPel = 32; mode.dmDisplayFrequency = 60; mode.dmPosition.x = display.rect.left;
            current.push_back(mode); media[i]->set_display(display);
        }
    }
    std::vector<DisplayInfo> displays() override { std::lock_guard lock(mutex); return outputs; }
    bool query(const std::wstring& device, DWORD index, DEVMODEW& mode, std::string* error) override {
        std::lock_guard lock(mutex);
        const auto found = std::find_if(outputs.begin(), outputs.end(), [&](const auto& d) { return d.device_name == device; });
        if (found == outputs.end()) return false;
        const auto i = static_cast<size_t>(found - outputs.begin());
        if (index == ENUM_CURRENT_SETTINGS) {
            if (fail_query_once) { fail_query_once = false; if (error) *error = "simulated post-write readback failure"; return false; }
            mode = current[i]; return true;
        }
        if (index > 1) return false;
        mode = current[i];
        mode.dmPelsWidth = index ? (i ? 1280 : 1024) : (i ? 800 : 640);
        mode.dmPelsHeight = index ? 768 : (i ? 600 : 480);
        return true;
    }
    bool change(const std::wstring& device, const DEVMODEW& mode, std::string* error) override {
        std::lock_guard lock(mutex);
        const auto found = std::find_if(outputs.begin(), outputs.end(), [&](const auto& d) { return d.device_name == device; });
        if (found == outputs.end()) return false;
        const auto i = static_cast<size_t>(found - outputs.begin());
        const bool restore = mode.dmPelsWidth == (i ? 800u : 640u);
        if (restore) ++restore_attempts;
        if (restore && restore_hook) restore_hook();
        if ((restore && reject_restore) || (!restore && reject_apply)) {
            if (error) *error = restore ? "simulated mode restore refusal" : "simulated mode apply refusal";
            return false;
        }
        ++writes;
        current[i].dmPelsWidth = mode.dmPelsWidth; current[i].dmPelsHeight = mode.dmPelsHeight;
        current[i].dmDisplayFrequency = mode.dmDisplayFrequency;
        found->width = mode.dmPelsWidth; found->height = mode.dmPelsHeight;
        found->rect.right = found->rect.left + found->width; found->rect.bottom = found->height;
        media[i]->set_display(*found);
        media[i]->reinit_fails = !restore && fail_capture_in_new_mode;
        if (restore) media[i]->reset_requested = true;
        if (!restore && fail_readback.exchange(false)) fail_query_once = true;
        if (restore && replace_right_on_restore.exchange(false)) {
            outputs[1].adapter_luid.LowPart += 10;
            media[1]->set_display(outputs[1]);
        }
        return true;
    }
};
struct HostModeFixture {
    Fixture fixture;
    std::shared_ptr<host_test::MediaState> right = std::make_shared<host_test::MediaState>();
    std::shared_ptr<HostModeBackend> backend = std::make_shared<HostModeBackend>(fixture.media, right);
    std::atomic<bool> fail_new_encoder{false};
    HostModeFixture() {
        fixture.config.display_modes = backend;
        fixture.config.displays = [state = backend] { return state->displays(); };
        fixture.config.capture_factory = [this](const DisplayInfo& display, const CaptureConfig&, std::string*) {
            return std::make_unique<host_test::Capture>(display.device_name == L"test-display" ? fixture.media : right, display);
        };
        fixture.config.encoder_factory = [this](ID3D11Device*, const EncoderConfig& config, std::string* error) -> std::unique_ptr<IVideoEncoder> {
            if (config.width == 1024 && fail_new_encoder) { *error = "simulated new-mode encoder refusal"; return nullptr; }
            return std::make_unique<host_test::Encoder>(config.width == 800 || config.width == 1280 ? right : fixture.media, config);
        };
        fixture.config.cursor_sampler = [](const DisplayInfo&, CursorInfo&) { return false; };
        fixture.start();
    }
    ~HostModeFixture() { fixture.host->stop(); }
};
void set_test_mode(QuicSession& viewer, uint64_t id, DisplayModeCode expected,
                   uint16_t wanted_width = 1024, uint16_t wanted_height = 768, uint16_t display = 0) {
    require(viewer.request_set_display_mode(display, wanted_width, wanted_height, 60, id).ok(), "send production mode change over QUIC");
    uint16_t index = 0, width = 0, height = 0, hz = 0; uint64_t returned = 0;
    DisplayModeCode code; std::string reason;
    require(until([&] { return viewer.take_display_mode_result(index, width, height, hz, code, reason, &returned); }, 8s) &&
            returned == id && index == display && width == wanted_width && height == wanted_height && hz == 60 && code == expected,
            "mode answer retains caller identity and reports the expected outcome");
}
void host_mode_failure(const std::string& kind) {
    HostModeFixture f;
    f.backend->reject_apply = kind == "apply";
    f.backend->fail_readback = kind == "readback";
    f.backend->fail_capture_in_new_mode = kind == "capture";
    f.fail_new_encoder = kind == "encoder";
    auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*viewer, 640), "mode fixture starts at original resolution");
    require(viewer->request_display_modes(0, 601).ok(), "query production mode list");
    DisplayModeList list;
    require(until([&] { return viewer->take_display_modes(list); }) && list.request_id == 601 && list.code == DisplayModeCode::Ok &&
            list.modes.size() == 2 && list.modes[0].width == 1024, "injected OS modes traverse the production list path");
    const bool success = kind == "normal";
    set_test_mode(*viewer, 602, success ? DisplayModeCode::Ok : DisplayModeCode::Failed);
    require(f.backend->writes == (success ? 1u : kind == "apply" ? 0u : 2u),
            "failed post-write mode is rolled back and refused apply performs no write");
    require(viewer->request_keyframe().ok() && picture(*viewer, success ? 1024 : 640),
            "mode result leaves a working picture at the applied or restored resolution");
    finish(viewer);
    require(until([&] { return f.backend->displays()[0].width == 640; }), "disconnect restores the saved original mode");
    require(until([&] { return f.fixture.media->capture_created == f.fixture.media->capture_destroyed &&
            f.fixture.media->encoder_created == f.fixture.media->encoder_destroyed; }), "mode session releases capture and encoder resources");
    require(f.fixture.media->wrong_thread == 0, "mode recovery keeps media resources on their owner thread");
}
void host_mode_restore_before_selection(bool subscription) {
    HostModeFixture f;
    auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*viewer, 640), "selection fixture starts at original mode");
    set_test_mode(*viewer, 701, DisplayModeCode::Ok);
    require(picture(*viewer, 1024), "modified mode streams before a conflicting selection");
    f.backend->reject_restore = true;
    if (subscription) {
        const auto refused = subscriptions(*viewer, {0, {}, {}, {1}}, DisplaySwitchCode::Failed);
        require(refused.streams.size() == 1 && refused.streams[0].info.width == 1024,
                "refused subscription retains the current modified output");
    } else {
        switch_to(*viewer, 1, DisplaySwitchCode::Failed);
    }
    require(f.backend->restore_attempts == 1 && f.backend->writes == 1 &&
            f.backend->displays()[0].width == 1024, "failed restore retains the recovery obligation");
    require(f.fixture.host->status().display_mode_recoveries_pending == 1 &&
            !f.fixture.host->status().display_mode_recovery_error.empty(),
            "active viewer restore failure remains visible in host recovery status");
    DisplayRecoveryState observed;
    require(until([&] { return viewer->take_display_recovery_state(observed) && observed.pending == 1; }) &&
            !observed.reason.empty(), "active restore failure reaches the desktop viewer over QUIC");
    require(until([&] { return f.right->capture_created == f.right->capture_destroyed &&
            f.right->encoder_created == f.right->encoder_destroyed; }), "refused selection releases its prepared pipeline");
    require(viewer->request_keyframe().ok() && picture(*viewer, 1024), "refused selection keeps the original pipeline usable");
    f.backend->reject_restore = false;
    if (subscription) {
        const auto selected = subscriptions(*viewer, {0, {}, {}, {1}});
        require(selected.streams.size() == 1 && selected.streams[0].info.width == 800,
                "subscription retry selects the requested output");
        subscription_pictures(*viewer, selected);
    } else {
        switch_to(*viewer, 1, DisplaySwitchCode::Ok);
        require(picture(*viewer, 800), "switch retry selects the requested output");
    }
    require(f.backend->displays()[0].width == 640 && f.backend->writes == 2,
            "old mode is restored before committing the new selection");
    require(until([&] { return viewer->take_display_recovery_state(observed) && observed.pending == 0; }) &&
            observed.restored == 1 && observed.skipped == 0 && observed.reason.empty(),
            "successful retry publishes restoration separately from pending and error");
    finish(viewer);
}

void host_mode_retained_and_empty() {
    HostModeFixture f;
    auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*viewer, 640), "empty-selection fixture starts at original mode");
    set_test_mode(*viewer, 801, DisplayModeCode::Ok);
    require(picture(*viewer, 1024), "temporary mode is visible before adding output");
    const auto both = subscriptions(*viewer, {0, {}, {}, {0, 1}});
    require(both.streams.size() == 2 && f.backend->restore_attempts == 0 && f.backend->writes == 1,
            "adding another output retains the selected output's temporary mode");
    subscription_pictures(*viewer, both);
    const auto empty = subscriptions(*viewer, {0, {}, {}, {}});
    require(empty.streams.empty() && f.backend->writes == 2 && f.backend->displays()[0].width == 640,
            "selecting no outputs restores before releasing the last mode owner");
    require(until([&] { return f.fixture.media->capture_created == f.fixture.media->capture_destroyed &&
            f.right->capture_created == f.right->capture_destroyed; }), "empty selection releases both capture pipelines");
    finish(viewer);
}
void host_mode_restore_changes_target(bool subscription) {
    HostModeFixture f;
    auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*viewer, 640), "replacement fixture starts at original mode");
    set_test_mode(*viewer, 901, DisplayModeCode::Ok);
    require(picture(*viewer, 1024), "temporary mode streams before restoration replaces the other adapter");
    f.backend->replace_right_on_restore = true;
    if (subscription) {
        const auto result = subscriptions(*viewer, {0, {}, {}, {1}}, DisplaySwitchCode::Busy);
        require(result.streams.size() == 1 && result.streams[0].display_index == 0,
                "changed target cannot replace the retained subscription");
    } else switch_to(*viewer, 1, DisplaySwitchCode::Busy);
    require(f.backend->writes == 2 && f.backend->displays()[0].width == 640,
            "original mode was restored even though target preparation became obsolete");
    require(until([&] { return f.right->capture_created == f.right->capture_destroyed; }),
            "obsolete prepared target is released");
    require(viewer->request_keyframe().ok() && picture(*viewer, 640), "retained original output recovers at its restored size");
    if (subscription) subscription_pictures(*viewer, subscriptions(*viewer, {0, {}, {}, {1}}));
    else { switch_to(*viewer, 1, DisplaySwitchCode::Ok); require(picture(*viewer, 800), "new target revision succeeds on retry"); }
    finish(viewer);
}
void host_mode_rollback_retry() {
    HostModeFixture f;
    auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*viewer, 640), "rollback-retry fixture starts at original mode");
    f.backend->fail_readback = true;
    f.backend->reject_restore = true;
    set_test_mode(*viewer, 1001, DisplayModeCode::Failed);
    require(f.backend->writes == 1 && f.backend->restore_attempts == 1,
            "post-write rollback refusal retains a pending original mode");
    require(viewer->request_keyframe().ok() && picture(*viewer, 1024),
            "failed rollback describes and streams the actual new mode");
    f.backend->reject_restore = false;
    switch_to(*viewer, 1, DisplaySwitchCode::Ok);
    require(picture(*viewer, 800) && f.backend->writes == 2 && f.backend->displays()[0].width == 640,
            "later selection retries and completes the outstanding rollback");
    finish(viewer);
}

void host_mode_departed_recovery() {
    HostModeFixture f;
    auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*viewer, 640), "departing mode owner starts at original size");
    const auto owner_id = f.fixture.host->status().connection_id;
    set_test_mode(*viewer, 1101, DisplayModeCode::Ok);
    require(picture(*viewer, 1024), "departing owner applies temporary mode");
    f.backend->reject_restore = true;
    finish(viewer);
    require(until([&] { return f.backend->restore_attempts != 0 && f.fixture.host->viewers().empty(); }),
            "departed session releases the viewer despite restore refusal");
    const auto pending = f.fixture.host->status();
    require(pending.display_mode_recoveries_pending == 1 && !pending.display_mode_recovery_error.empty(),
            "listener status retains the departed viewer's unresolved mode");
    const auto cleanup = pending_display_result(*f.fixture.host, owner_id, "display_mode");
    require(cleanup.observed && cleanup.owner_released && cleanup.restoration_required &&
            cleanup.outcome == DisplayCleanupOutcome::Failed && !cleanup.complete() && !cleanup.error.empty(),
            "input and media completion cannot erase the departed connection's failed mode result");
    require(until([&] { return f.fixture.media->capture_created == f.fixture.media->capture_destroyed &&
            f.fixture.media->encoder_created == f.fixture.media->encoder_destroyed; }),
            "pending restore retains no viewer media resources");
    auto observer = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 1);
    require(picture(*observer, 800), "new view-only connection opens while a departed mode is pending");
    DisplayRecoveryState observed;
    require(until([&] { return observer->take_display_recovery_state(observed) && observed.pending == 1; }) &&
            !observed.reason.empty(), "another view-only connection receives host-wide pending recovery");
    f.backend->reject_restore = false;
    require(until([&] { return f.backend->displays()[0].width == 640; }, 4s),
            "listener retries failed mode recovery after its viewer has gone");
    require(f.backend->writes == 2 && f.fixture.host->running(),
            "deferred restore writes the original mode exactly once and keeps the listener alive");
    require(until([&] { return f.fixture.host->status().display_mode_recoveries_pending == 0; }),
            "successful retry clears pending recovery status");
    require(f.fixture.host->status().display_recovery.restored == 1,
            "departed restoration contributes one completed result");
    require(!pending_display_result(*f.fixture.host, owner_id, "display_mode").observed,
            "only the confirmed mode retry clears the departed connection's cleanup record");
    require(until([&] { return observer->take_display_recovery_state(observed) && observed.pending == 0; }) &&
            observed.restored == 1 && observed.reason.empty(), "host retry publishes completion to another connection");
    finish(observer);
}

void host_mode_live_ownership() {
    HostModeFixture f;
    auto owner = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*owner, 640), "mode owner starts at original size");
    set_test_mode(*owner, 1201, DisplayModeCode::Ok);
    require(picture(*owner, 1024), "mode owner streams its temporary size");
    f.fixture.host->set_permissions(kPermissionAll & ~kPermissionInput);
    require(until([&] { return !(owner->permissions() & kPermissionInput); }), "owner relinquishes control");
    auto next = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require((next->permissions() & kPermissionInput) && picture(*next, 1024),
            "new controller can observe the existing temporary mode");
    set_test_mode(*next, 1200, DisplayModeCode::Busy);
    set_test_mode(*next, 1202, DisplayModeCode::Busy, 640, 480);
    require(f.backend->writes == 1 && picture(*owner, 1024),
            "control transfer cannot overwrite another live connection's saved original");
    finish(owner);
    require(until([&] { return f.backend->displays()[0].width == 640; }), "mode owner restores on departure");
    require(next->request_keyframe().ok() && picture(*next, 640), "surviving viewer receives the restored topology and size");
    set_test_mode(*next, 1203, DisplayModeCode::Ok);
    require(picture(*next, 1024), "new controller can change mode after ownership is released");
    finish(next);
    require(until([&] { return f.backend->displays()[0].width == 640; }), "new connection restores the true original baseline");
}

void host_mode_pending_ownership() {
    HostModeFixture f;
    auto owner = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*owner, 640), "pending owner starts at original mode");
    set_test_mode(*owner, 1301, DisplayModeCode::Ok);
    require(picture(*owner, 1024), "pending owner applies mode");
    f.backend->reject_restore = true;
    finish(owner);
    require(until([&] { return f.fixture.host->status().display_mode_recoveries_pending == 1; }),
            "failed mode is retained by the listener");
    auto next = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*next, 1024), "next viewer sees actual mode while recovery is pending");
    set_test_mode(*next, 1302, DisplayModeCode::Busy);
    set_test_mode(*next, 1303, DisplayModeCode::Busy, 640, 480);
    require(f.backend->writes == 1, "next viewer cannot adopt or overwrite the pending mode baseline");
    f.backend->reject_restore = false;
    require(until([&] { return f.fixture.host->status().display_mode_recoveries_pending == 0; }, 4s),
            "pending mode recovers while the next viewer remains connected");
    require(next->request_keyframe().ok() && picture(*next, 640), "surviving viewer follows deferred recovery");
    set_test_mode(*next, 1304, DisplayModeCode::Ok);
    require(picture(*next, 1024), "new mode can start after deferred recovery completes");
    finish(next);
    require(until([&] { return f.backend->displays()[0].width == 640; }), "new owner restores original baseline");
}

void host_mode_pending_external_change(bool adapter) {
    HostModeFixture f;
    auto owner = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*owner, 640), "external-change owner starts at original mode");
    set_test_mode(*owner, 1401, DisplayModeCode::Ok);
    require(picture(*owner, 1024), "external-change owner applies mode");
    f.backend->reject_restore = true;
    finish(owner);
    require(until([&] { return f.fixture.host->status().display_mode_recoveries_pending == 1; }),
            "external-change fixture retains failed restore");
    {
        std::lock_guard lock(f.backend->mutex);
        if (adapter) f.backend->outputs[0].adapter_luid.LowPart += 10;
        else {
            f.backend->current[0].dmPelsWidth = 900;
            f.backend->outputs[0].width = 900;
            f.backend->outputs[0].rect.right = 900;
        }
        f.fixture.media->set_display(f.backend->outputs[0]);
    }
    f.backend->reject_restore = false;
    require(until([&] { return f.fixture.host->status().display_mode_recoveries_pending == 0; }, 4s),
            "external edit or adapter replacement invalidates the queued restore");
    require(f.fixture.host->status().display_recovery.skipped == 1 &&
            f.fixture.host->status().display_recovery.restored == 0,
            "external changes are reported as skipped, never restored");
    require(f.backend->writes == 1 && f.backend->displays()[0].width == (adapter ? 1024u : 900u),
            "deferred recovery does not overwrite externally owned output state");
}

void host_mode_shutdown_recovery(bool persistent) {
    HostModeFixture f;
    auto owner = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*owner, 640), "shutdown owner starts at original mode");
    set_test_mode(*owner, 1501, DisplayModeCode::Ok);
    require(picture(*owner, 1024), "shutdown owner applies mode");
    f.backend->reject_restore = true;
    auto stopped = std::async(std::launch::async, [&] { f.fixture.host->stop(); });
    require(until([&] { return f.backend->restore_attempts != 0; }), "shutdown attempts mode recovery");
    if (!persistent) f.backend->reject_restore = false;
    finish(owner); // Complete QUIC's existing stats/FIN exchange before timing mode recovery.
    require(stopped.wait_for(4s) == std::future_status::ready, "shutdown has a bounded mode retry budget");
    stopped.get();
    const auto status = f.fixture.host->status();
    require(!f.fixture.host->running() && f.backend->displays()[0].width == (persistent ? 1024u : 640u),
            "shutdown reports the actual final mode after retries");
    require(status.display_mode_recoveries_pending == (persistent ? 1u : 0u) &&
            status.display_mode_recovery_error.empty() != persistent,
            "persistent shutdown failure remains visible instead of being reported as restored");
}

void host_mode_independent_ownership() {
    HostModeFixture f;
    auto owner = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*owner, 640), "independent owner starts on left output");
    set_test_mode(*owner, 1601, DisplayModeCode::Ok);
    require(picture(*owner, 1024), "left output is changed");
    f.backend->reject_restore = true;
    finish(owner);
    require(until([&] { return f.fixture.host->status().display_mode_recoveries_pending == 1; }),
            "left output has an outstanding recovery");
    auto next = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 1);
    require(picture(*next, 800), "next controller starts on independent right output");
    set_test_mode(*next, 1602, DisplayModeCode::Ok, 1280, 768, 1);
    require(picture(*next, 1280) && f.backend->writes == 2,
            "pending recovery does not block a different output");
    f.backend->reject_restore = false;
    require(until([&] { return f.fixture.host->status().display_mode_recoveries_pending == 0; }, 4s),
            "left recovery completes while the right mode is still owned");
    require(f.backend->displays()[0].width == 640 && f.backend->displays()[1].width == 1280,
            "recovering the departed output preserves the live output's mode");
    finish(next);
    require(until([&] { return f.backend->displays()[1].width == 800; }) && f.backend->writes == 4,
            "each output returns to its own saved baseline");
}

void host_mode_no_write_ownership(bool current) {
    HostModeFixture f;
    auto owner = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*owner, 640), "no-write owner starts at original mode");
    f.backend->reject_apply = !current;
    set_test_mode(*owner, 1701, current ? DisplayModeCode::Ok : DisplayModeCode::Failed,
                  current ? 640 : 1024, current ? 480 : 768);
    require(f.backend->writes == 0, "current mode or rejected apply performs no write");
    f.fixture.host->set_permissions(kPermissionAll & ~kPermissionInput);
    require(until([&] { return !(owner->permissions() & kPermissionInput); }), "no-write owner releases control");
    f.backend->reject_apply = false;
    auto next = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    require(picture(*next, 640), "next controller shares the original display");
    set_test_mode(*next, 1702, DisplayModeCode::Ok);
    require(picture(*next, 1024), "no-write request leaves no stale ownership reservation");
    finish(owner);
    require(f.backend->writes == 1, "old no-write session does not restore the new owner's mode");
    finish(next);
    require(until([&] { return f.backend->displays()[0].width == 640; }), "new writer restores original baseline");
}

void display_mode_cleanup_observations() {
    DisplayCleanupObservation result;
    std::weak_ptr<HostModeBackend> backend_lifetime;
    {
        auto backend = std::make_shared<HostModeBackend>(
            std::make_shared<host_test::MediaState>(), std::make_shared<host_test::MediaState>());
        backend_lifetime = backend;
        DisplayModeRecovery recovery(backend);
        auto session = recovery.open();
        result = session->observe();
        std::string error;
        bool busy = false, changed = false;
        require(!DisplayCleanupObservation{}.complete() && !result.complete(),
                "unknown and still-owned display mode results cannot prove cleanup");
        require(session->save(backend->displays()[0], &error, &busy) && !busy &&
                    session->apply({1024, 768, 60, false}, &error, &changed) && changed,
                "mode cleanup observation uses the real mode owner with a synthetic platform");
        backend->reject_restore = true;
        require(session->release(&error) == ModeRestore::Failed,
                "failed mode release retains its restoration obligation");
        session.reset();
        auto failed = result.status();
        require(failed.owner_released && failed.restoration_required && !failed.complete() &&
                    failed.outcome == DisplayCleanupOutcome::Failed && !failed.error.empty(),
                "mode result survives endpoint destruction with its real failure");
        backend->reject_restore = false;
        std::promise<void> entered, release;
        auto released = release.get_future().share();
        backend->restore_hook = [&] { entered.set_value(); (void)released.wait_for(5s); };
        auto worker = std::async(std::launch::async, [&] { recovery.retry([](const std::string&) {}, true); });
        const bool entered_restore = entered.get_future().wait_for(2s) == std::future_status::ready;
        auto read = std::async(std::launch::async, [&] { return result.status(); });
        const bool read_ready = read.wait_for(200ms) == std::future_status::ready;
        release.set_value();
        worker.get();
        const auto during = read.get();
        require(entered_restore && read_ready && during.in_progress && !during.complete(),
                "result queries remain responsive while the mode restoration API is in flight");
        backend->restore_hook = {};
        require(result.complete() && result.status().outcome == DisplayCleanupOutcome::Restored &&
                    backend->displays()[0].width == 640,
                "verified mode retry publishes completion to the old result token");
        const auto first_id = result.status().recovery_id;
        auto next = recovery.open();
        auto next_result = next->observe();
        require(next_result.status().recovery_id != first_id && !next_result.complete() && result.complete(),
                "new mode owners cannot reopen a completed previous connection's proof");
        next.reset();
        require(next_result.complete() && !next_result.status().restoration_required,
                "a never-applied mode releases without claiming an OS restoration");
    }
    require(backend_lifetime.expired() && result.complete(),
            "retaining completed mode evidence does not retain its backend");
}

void display_topology_cleanup_observations() {
    DisplayTopologyRecovery recovery;
    auto state = std::make_shared<TopologyResultState>();
    auto backend = recovery.track(std::make_unique<HostTopologyBackend>(state));
    auto result = DisplayTopologyRecovery::observe_cleanup(*backend);
    std::string error;
    require(!result.complete() && backend->arm(&error) && backend->isolate(&error),
            "topology observation starts with a real owned synthetic change");
    state->reject = true;
    require(!backend->restore(&error), "unconfirmed topology restoration remains pending");
    backend.reset();
    require(result.status().owner_released && !result.complete() && state->destroyed == 0,
            "departed topology evidence retains the obligation without owning the backend");
    state->confirmed = state->skipped = true;
    require(recovery.status().pending == 0 && result.complete() && state->destroyed == 1 &&
                result.status().outcome == DisplayCleanupOutcome::PreservedExternal,
            "confirmed external-layout preservation releases the backend before completing evidence");
    auto next_state = std::make_shared<TopologyResultState>();
    auto next = recovery.track(std::make_unique<HostTopologyBackend>(next_state));
    auto next_result = DisplayTopologyRecovery::observe_cleanup(*next);
    require(next->arm(&error) && !next_result.complete() && result.complete(),
            "another topology owner cannot inherit or invalidate a completed old result");
    require(next->restore(&error) && !next_result.complete(),
            "restoration while the topology owner is still alive is not final retirement");
    next.reset();
    require(next_result.complete() && next_state->destroyed == 1 &&
                next_result.status().outcome == DisplayCleanupOutcome::Unchanged,
            "an armed but unchanged topology has explicit unchanged retirement evidence");
}

void display_control_topology() {
    TwoDisplays f;
    ServerInfo initial;
    auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0, &initial);
    const auto old = initial.display_topology_revision;
    require(old != 0, "desktop handshake publishes nonzero topology revision");
    f.reversed = true;
    ServerInfo update;
    require(until([&] {
        return viewer->take_stream_update(update) && update.display_topology_revision != old;
    }), "single-stream viewer receives index reorder without capture reset");
    const auto current = update.display_topology_revision;
    require(update.displays.size() == 2 && update.displays[0].name == "test-display-2" &&
            f.left->resets == 0, "topology publication keeps selected capture alive");
    require(viewer->request_display_switch(1, 401, old).ok(), "send stale indexed switch");
    uint16_t index = 0; uint64_t id = 0;
    DisplaySwitchCode code; std::string reason;
    require(until([&] { return viewer->take_display_switch_result(index, code, reason, &id); }) &&
            id == 401 && code == DisplaySwitchCode::Busy, "stale switch is refused with its caller id");
    require(viewer->request_display_modes(1, 402, old).ok(), "send stale mode query");
    DisplayModeList modes;
    require(until([&] { return viewer->take_display_modes(modes); }) &&
            modes.request_id == 402 && modes.code == DisplayModeCode::Busy && modes.modes.empty(),
            "stale query cannot enumerate the replacement index");
    require(viewer->request_set_display_mode(1, 800, 600, 60, 403, old).ok(), "send stale mode change");
    uint16_t width = 0, height = 0, hz = 0; DisplayModeCode mode;
    require(until([&] { return viewer->take_display_mode_result(index, width, height, hz, mode, reason, &id); }) &&
            id == 403 && mode == DisplayModeCode::Busy, "stale mode change is refused before OS enumeration");
    CaptureDisplaysRequest request{404, {}, {}, {0}};
    require(viewer->request_capture_displays(request, old).ok(), "send stale subscription selection");
    CaptureDisplaysResult selected;
    require(until([&] { return viewer->take_capture_displays_result(selected) && selected.request_id == 404; }) &&
            selected.code == DisplaySwitchCode::Busy && selected.streams.size() == 1 &&
            selected.streams[0].info.width == 640, "stale selection preserves original output after renumbering");
    request.request_id = 405;
    require(viewer->request_capture_displays(request, current).ok(), "select replacement index with current revision");
    require(until([&] { return viewer->take_capture_displays_result(selected) && selected.request_id == 405; }) &&
            selected.code == DisplaySwitchCode::Ok && selected.streams.size() == 1 &&
            selected.streams[0].info.width == 800, "current selection reaches the intended announced output");
    subscription_pictures(*viewer, selected);
    f.right_adapter = 1;
    require(until([&] {
        return viewer->take_stream_update(update) && update.display_topology_revision != current;
    }), "replacement adapter advances revision even with the same name and rectangle");
    require(viewer->request_display_modes(0, 406, current).ok(), "query previous adapter generation");
    require(until([&] { return viewer->take_display_modes(modes); }) &&
            modes.request_id == 406 && modes.code == DisplayModeCode::Busy,
            "same-name replacement cannot reuse previous generation's mode query");
    finish(viewer);
}

void display_topology_during_open() {
    for (bool multiple : {false, true}) {
        TwoDisplays f;
        ServerInfo initial;
        auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0, &initial);
        f.reorder_when_opening_right = true;
        uint16_t index = 0; uint64_t id = 0;
        DisplaySwitchCode code; std::string reason;
        CaptureDisplaysResult result;
        if (multiple) {
            require(viewer->request_capture_displays({501, {}, {}, {1}}, initial.display_topology_revision).ok(),
                    "open new subscription that changes topology during capture initialization");
            require(until([&] { return viewer->take_capture_displays_result(result) && result.request_id == 501; }) &&
                    result.code == DisplaySwitchCode::Busy && result.streams.size() == 1 &&
                    result.streams[0].info.width == 640, "slow subscription preparation refuses stale commit and retains original capture");
            subscription_pictures(*viewer, result);
        } else {
            require(viewer->request_display_switch(1, 501, initial.display_topology_revision).ok(),
                    "open switch target that changes topology during capture initialization");
            require(until([&] { return viewer->take_display_switch_result(index, code, reason, &id); }) &&
                    id == 501 && code == DisplaySwitchCode::Busy, "slow switch preparation refuses stale commit");
            require(viewer->request_keyframe().ok() && picture(*viewer, 640), "refused switch keeps the previous picture alive");
        }
        require(until([&] { return f.right->capture_created == f.right->capture_destroyed; }),
                "uncommitted replacement capture releases its resources");
        if (multiple) {
            result = subscriptions(*viewer, {0, {}, {}, {0}});
            require(result.streams.size() == 1 && result.streams[0].info.width == 800,
                    "fresh subscription uses newly announced output map");
            subscription_pictures(*viewer, result);
        } else {
            switch_to(*viewer, 0, DisplaySwitchCode::Ok);
            require(picture(*viewer, 800), "fresh switch succeeds after canceled preparation");
        }
        finish(viewer);
    }
}

void multiple_display_recovery_isolation() {
    TwoDisplays f(VideoCodec::Hevc);
    auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0);
    auto both = subscriptions(*viewer, {0, {}, {}, {0, 1}});
    subscription_pictures(*viewer, both);
    f.right->reinit_fails = true;
    f.right->reset_requested = true;
    require(until([&] { return f.right->resets > 0; }), "one source attempts its failed reset");
    auto left = both;
    std::erase_if(left.streams, [](const auto& stream) { return stream.display_index != 0; });
    subscription_pictures(*viewer, left);
    require(viewer->peer_alive() && audio(*viewer), "failed reset does not close the other screen or audio");
    const auto selected = subscriptions(*viewer, {0, {}, {}, {0, 1}});
    require(selected.streams.size() == both.streams.size() &&
            selected.streams[0].stream_id == both.streams[0].stream_id &&
            selected.streams[1].stream_id == both.streams[1].stream_id,
            "selection during recovery preserves both stream identities");
    auto observer = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0, nullptr,
        kVideoCodecH264, StreamCodecPreference::H264);
    require(picture(*observer, 640), "another viewer can join a healthy screen while a source is unavailable");
    subscription_pictures(*viewer, left, VideoCodec::H264);
    const auto encoders_before_recovery = f.right->encoder_created.load();
    f.right->fail_encode_codecs = kVideoCodecAll;
    f.right->reinit_fails = false;
    require(until([&] {
        FrameHeader header; std::vector<uint8_t> bytes;
        viewer->receive_frame(header, bytes, 10ms);
        return f.right->encoder_created > encoders_before_recovery;
    }),
            "recovered capture attempts to rebuild its unavailable hardware encoder");
    auto during_encoder_failure = subscriptions(*viewer, {0, {}, {}, {0, 1}});
    require(during_encoder_failure.streams.size() == 2 && viewer->peer_alive(),
            "encoder recovery preserves subscriptions and accepts controls");
    subscription_pictures(*viewer, left, VideoCodec::H264);
    auto later = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0, nullptr,
        kVideoCodecH264, StreamCodecPreference::H264);
    require(picture(*later, 640), "unavailable encoder does not block another viewer's healthy display");
    f.right->fail_encode_codecs = 0;
    subscription_pictures(*viewer, both, VideoCodec::H264);
    require(f.left->resets == 0 && f.left->capture_created == 1 && f.right->capture_created == 1,
            "failed source recovers with the current codec without rebuilding neighbours");
    finish(observer);
    finish(later);
    subscription_pictures(*viewer, both, VideoCodec::Hevc);
    finish(viewer);
}

void multiple_display_failures_and_votes() {
    TwoDisplays f;
    auto a = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0, nullptr,
        kVideoCodecAll, StreamCodecPreference::Hevc);
    require(picture(*a, 640), "start multi-display rollback scenario");
    f.refuse_right = true;
    auto refused = subscriptions(*a, {0, {}, {}, {1}}, DisplaySwitchCode::Failed);
    require(refused.streams.size() == 1 && refused.streams[0].display_index == 0,
            "failed replacement retains the original subscription");
    subscription_pictures(*a, refused, VideoCodec::Hevc);
    f.refuse_right = false;
    f.right->fail_encode_codecs = kVideoCodecAll;
    refused = subscriptions(*a, {0, {1}, {}, {}}, DisplaySwitchCode::Failed);
    subscription_pictures(*a, refused, VideoCodec::Hevc);
    require(f.left->capture_created == 1 && f.left->capture_destroyed == 0,
            "failed target encoder does not replace the original source");
    f.right->fail_encode_codecs = 0;
    auto both = subscriptions(*a, {0, {}, {}, {0, 1}});
    subscription_pictures(*a, both, VideoCodec::Hevc);
    const auto invalid = subscriptions(*a, {0, {}, {99}, {}});
    require(invalid.streams.size() == 2, "invalid sub request preserves both active streams");
    auto b = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0, nullptr,
        kVideoCodecAll, StreamCodecPreference::H264);
    auto c = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 1, nullptr,
        kVideoCodecAll, StreamCodecPreference::H264);
    subscription_pictures(*a, both, VideoCodec::H264);
    require(picture(*b, 640) && picture(*c, 800), "two H264 voters win over one HEVC viewer with two subscriptions");
    finish(b); finish(c);
    subscription_pictures(*a, both, VideoCodec::Hevc);
    finish(a);
}

void multiple_displays_backpressure() {
    TwoDisplays f;
    f.left->moving = f.right->moving = true;
    auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0);
    auto both = subscriptions(*viewer, {0, {1}, {}, {}});
    subscription_pictures(*viewer, both);
    auto other = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 1);
    const auto until_stalled = std::chrono::steady_clock::now() + 800ms;
    unsigned other_frames = 0;
    while (std::chrono::steady_clock::now() < until_stalled) {
        FrameHeader frame; std::vector<uint8_t> bytes;
        if (other->receive_frame(frame, bytes, 20ms).ok()) ++other_frames;
    }
    require(other_frames > 4, "another viewer continues while the two-stream viewer stops reading");
    const auto changed_at = std::chrono::steady_clock::now();
    const auto retained = subscriptions(*viewer, {0, {}, {1}, {}});
    require(retained.streams.size() == 1 && std::chrono::steady_clock::now() - changed_at < 1s,
            "stalled multi-stream viewer can still change subscriptions promptly");
    subscription_pictures(*viewer, retained);
    both = subscriptions(*viewer, {0, {0}, {}, {}});
    subscription_pictures(*viewer, both);
    std::map<uint32_t, unsigned> counts;
    require(until([&] {
        FrameHeader frame; std::vector<uint8_t> bytes;
        if (viewer->receive_frame(frame, bytes, 20ms).ok()) ++counts[frame.stream_id];
        return counts[both.streams[0].stream_id] >= 5 && counts[both.streams[1].stream_id] >= 5;
    }), "both moving displays make progress after the delivery window recovers");
    require(f.left->capture_created == 2 && f.right->capture_created == 1,
            "resubscribe rebuilds only a released source and preserves the other viewer's source");
    finish(viewer); finish(other);
}

void multiple_display_cursors() {
    TwoDisplays f;
    CursorInfo left, right;
    left.visible = left.position_valid = left.shape_valid = true;
    left.position = {80, 60};
    left.width = left.height = 4; left.content_id = 123;
    left.hotspot = {2, 3};
    left.bitmap.assign(64, 0x80);
    right = left; right.visible = false; right.position.x = -560;
    f.left->set_cursor(left); f.right->set_cursor(right);
    auto viewer = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0);
    auto other = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 1);
    CursorUpdate legacy;
    require(until([&] { return viewer->take_cursor_update(legacy); }) && legacy.visible &&
            legacy.x == 80 && legacy.y == 60 && legacy.hotspot_x == 2 && legacy.hotspot_y == 3 &&
            legacy.sprite == left.bitmap, "legacy viewer receives selected screen hotspot and sprite");
    auto both = subscriptions(*viewer, {0, {1}, {}, {}});
    auto stream_id = [](const CaptureDisplaysResult& result, uint16_t index) {
        for (const auto& entry : result.streams) if (entry.display_index == index) return entry.stream_id;
        throw std::runtime_error("missing cursor source");
    };
    const auto left_id = stream_id(both, 0), right_id = stream_id(both, 1);
    std::map<uint32_t, CursorUpdate> cursors;
    auto drain = [&] {
        DisplayCursorUpdate update;
        while (viewer->take_display_cursor_update(update))
            coalesce_cursor_update(cursors[update.stream_id], std::move(update.cursor));
    };
    require(until([&] { drain(); return cursors.size() == 2; }) &&
            cursors[left_id].visible && !cursors[right_id].visible && cursors[left_id].x == 80 &&
            cursors[right_id].x == -560 && cursors[left_id].hotspot_x == 2 &&
            cursors[left_id].hotspot_y == 3 && cursors[left_id].sprite == left.bitmap &&
            cursors[right_id].sprite == right.bitmap,
            "multi-stream activation snapshots each source including an already-delivered static shape");
    cursors.clear();
    require(viewer->request_cursor_shape(left_id, left.content_id).ok(),
            "viewer can ask for a cursor sprite again");
    require(until([&] {
        drain();
        return cursors.count(left_id) != 0 && cursors[left_id].sprite == left.bitmap;
    }), "host resends a cached sprite without waiting for pointer motion");
    cursors.clear();
    require(viewer->request_cursor_shape(left_id, left.content_id + 1).ok(),
            "viewer can ask for a shape the host has already left");
    std::this_thread::sleep_for(150ms);
    drain();
    require(cursors.count(left_id) == 0, "a request for an unknown cursor shape is ignored");
    require(until([&] { return other->take_cursor_update(legacy); }) && !legacy.visible &&
            legacy.x == -560, "another viewer retains its independently selected source cursor");
    require(other->request_cursor_shape(kCursorCurrentStream, right.content_id).ok() &&
            until([&] { return other->take_cursor_update(legacy); }) &&
            legacy.sprite == right.bitmap,
            "legacy cursor re-request resends the selected screen's sprite");

    left.visible = false; left.position.x = 672;
    right.visible = true; right.position.x = 32;
    f.left->set_cursor(left); f.right->set_cursor(right);
    require(until([&] { drain(); return !cursors[left_id].visible && cursors[right_id].visible &&
            cursors[left_id].x == 672 && cursors[right_id].x == 32; }),
            "cross-screen motion hides the old screen and uses the new screen's local coordinates");
    require(until([&] { return other->take_cursor_update(legacy) && legacy.visible && legacy.x == 32; }),
            "shared source sends the same new cursor to the other view-only connection");

    f.left->moving = f.right->moving = true;
    std::this_thread::sleep_for(700ms); // Neither viewer consumes video: the v52 window expires.
    left.position.x = 700; right.position.x = 60;
    f.left->set_cursor(left); f.right->set_cursor(right);
    require(until([&] { drain(); return cursors[left_id].x == 700 && cursors[right_id].x == 60; }),
            "current cursor bypasses both streams' stalled video backlog");
    require(until([&] { return other->take_cursor_update(legacy) && legacy.x == 60; }),
            "legacy cursor also keeps moving while its video window is blocked");
    auto kept = subscriptions(*viewer, {0, {}, {1}, {}});
    require(kept.streams.size() == 1 && kept.streams[0].stream_id == right_id,
            "retaining a screen preserves its cursor stream identity");
    cursors.clear();
    left.position.x = 720; right.position.x = 80;
    f.left->set_cursor(left); f.right->set_cursor(right);
    require(until([&] { drain(); return cursors.count(right_id) && cursors[right_id].x == 80; }) &&
            cursors.size() == 1, "unsubscribed screen stops publishing cursor state");
    both = subscriptions(*viewer, {0, {0}, {}, {}});
    const auto new_left_id = stream_id(both, 0);
    require(new_left_id != left_id && until([&] { drain(); return cursors.count(new_left_id) != 0; }) &&
            cursors[new_left_id].sprite == left.bitmap, "re-added screen has a new identity and complete cursor snapshot");
    subscriptions(*viewer, {});
    DisplayCursorUpdate update;
    require(!viewer->take_display_cursor_update(update), "empty set clears queued per-screen cursors");
    right.position.x = 100; f.right->set_cursor(right);
    require(until([&] { return other->take_cursor_update(legacy) && legacy.x == 100; }),
            "one viewer's empty set leaves another viewer's cursor subscription intact");
    finish(viewer); finish(other);
}

void independent_displays() {
    TwoDisplays f;
    ServerInfo a_info, b_info;
    auto a = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0, &a_info);
    auto b = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 1, &b_info);
    require(a_info.width == 640 && a_info.origin_x == 0 &&
            b_info.width == 800 && b_info.origin_x == 640, "Hello selects each connection's own display");
    require(picture(*a, 640) && picture(*b, 800), "two displays produce distinct encoded payloads");
    require(f.left->capture_created == 1 && f.right->capture_created == 1 &&
            f.left->encoder_created == 1 && f.right->encoder_created == 1,
            "one capture and encoder per subscribed display");
    auto c = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0);
    require(picture(*c, 640) && f.left->capture_created == 1 && f.left->encoder_created == 1,
            "late same-display viewer shares existing pipeline and gets static IDR");
    const std::string contents = "file transfer remains open across independent display selection";
    FileOffer offer;
    offer.transfer_id = 91;
    offer.name = "display-selection.txt";
    offer.size = contents.size();
    require(sha256(reinterpret_cast<const uint8_t*>(contents.data()), contents.size(), offer.sha256),
            "hash transfer spanning display switch");
    require(a->offer_file(offer).ok(), "begin file transfer before display switch");
    FileAnswer answer;
    require(until([&] { return a->take_file_answer(answer); }) && answer.code == FileCode::Ok,
            "host accepts transfer before subscription changes");
    const size_t split = contents.size() / 2;
    require(a->send_file_data(offer.transfer_id,
            reinterpret_cast<const uint8_t*>(contents.data()), split).ok(), "send first half before switch");
    const auto c_updates = c->stream_updates();
    switch_to(*a, 1, DisplaySwitchCode::Ok);
    ServerInfo changed;
    require(until([&] { return a->take_stream_update(changed) && changed.width == 800; }) &&
            changed.origin_x == 640 && picture(*a, 800), "first viewer switches its own subscription");
    require(c->request_keyframe().ok() && picture(*c, 640) && c->stream_updates() == c_updates,
            "first viewer switching does not redirect remaining viewers");
    require(f.left->capture_destroyed == 0 && f.left->encoder_destroyed == 0 &&
            f.right->capture_created == 1 && f.right->encoder_created == 1,
            "switch reuses target and preserves source resources still in use");
    require(a->send_file_data(offer.transfer_id,
            reinterpret_cast<const uint8_t*>(contents.data() + split), contents.size() - split).ok() &&
            a->finish_file_upload(offer.transfer_id).ok(), "finish same transfer after switch");
    FileResult uploaded;
    require(until([&] { return a->take_file_result(uploaded); }) && uploaded.code == FileCode::Ok &&
            uploaded.received == contents.size(), "display switch preserves transfer state and digest");
    std::ifstream saved(f.fixture.root / offer.name, std::ios::binary);
    const std::string received((std::istreambuf_iterator<char>(saved)), std::istreambuf_iterator<char>());
    require(received == contents, "transferred file matches across switch");
    saved.close();
    require(f.left->audio_sources == 1, "different displays still share one system audio source");
    finish(a);
    require(b->request_keyframe().ok() && picture(*b, 800) &&
            f.right->capture_created == 1 && f.right->encoder_created == 1,
            "first viewer leaving does not rebuild the remaining pipeline");
    switch_to(*b, 0, DisplaySwitchCode::Ok);
    require(until([&] { return b->take_stream_update(changed) && changed.width == 640; }) && picture(*b, 640),
            "view-only viewer switches without obtaining input control");
    require(!(b->permissions() & kPermissionInput), "display selection does not grant input control");
    require(!b->request_set_display_mode(0, 640, 480, 60).ok(),
            "view-only viewer still cannot change physical display mode");
    require(until([&] { return f.right->capture_destroyed == 1 && f.right->encoder_destroyed == 1; }),
            "last unsubscribe releases unused display pipeline");
    finish(c);
    require(b->request_keyframe().ok() && picture(*b, 640) &&
            f.left->capture_created == 1 && f.left->encoder_created == 1,
            "original display subscriber leaving preserves resources for the new subscriber");
    finish(b);
    require(until([&] { return f.left->capture_destroyed == 1 && f.left->encoder_destroyed == 1; }),
            "last viewer releases capture and encoder");
}

void refused_display_keeps_stream() {
    TwoDisplays f;
    auto a = f.fixture.connect();
    auto b = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput);
    require(picture(*a, 640) && picture(*b, 640), "both viewers start on shared display");
    switch_to(*b, 99, DisplaySwitchCode::NotFound);
    f.refuse_right = true;
    switch_to(*b, 1, DisplaySwitchCode::Failed);
    require(a->request_keyframe().ok() && b->request_keyframe().ok() &&
            picture(*a, 640) && picture(*b, 640), "invalid or unavailable target preserves both subscriptions");
    require(f.left->capture_created == 1 && f.left->encoder_created == 1 &&
            f.left->capture_destroyed == 0, "failed selection does not replace working media resources");
    f.refuse_right = false;
    switch_to(*b, 1, DisplaySwitchCode::Ok);
    require(picture(*b, 800), "same connection can retry after target recovers");
    finish(a);
    finish(b);
}

void concurrent_display_admission() {
    TwoDisplays f;
    std::vector<std::future<std::unique_ptr<QuicSession>>> connecting;
    for (uint16_t index : std::array<uint16_t, 4>{0, 1, 0, 1}) {
        connecting.push_back(std::async(std::launch::async, [&f, index] {
            return f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, index);
        }));
    }
    std::vector<std::unique_ptr<QuicSession>> viewers;
    for (auto& pending : connecting) viewers.push_back(pending.get());
    for (size_t i = 0; i < viewers.size(); ++i)
        require(picture(*viewers[i], i % 2 ? 800 : 640), "concurrent subscription receives its requested screen");
    require(f.left->capture_created == 1 && f.left->encoder_created == 1 &&
            f.right->capture_created == 1 && f.right->encoder_created == 1,
            "simultaneous joins create exactly one pipeline per display");
    f.reversed = true;
    auto renamed = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0);
    require(picture(*renamed, 800) && f.right->capture_created == 1 && f.right->encoder_created == 1,
            "renumbered display list reuses stable device identity");
    for (auto& viewer : viewers) finish(viewer);
    require(renamed->request_keyframe().ok() && picture(*renamed, 800),
            "renumbered subscription survives all earlier viewers leaving");
    finish(renamed);
}

void display_codec_intersection() {
    TwoDisplays f(VideoCodec::Hevc);
    ServerInfo info;
    auto a = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0, &info, kVideoCodecAll, StreamCodecPreference::Auto);
    require(info.codec == VideoCodec::Hevc && picture(*a, 640), "first display starts in HEVC");
    auto b = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 1,
                              &info, kVideoCodecH264);
    require(info.codec == VideoCodec::H264 && picture(*b, 800), "second display admits H264-only viewer");
    auto c = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 1, &info);
    require(info.codec == VideoCodec::H264 && picture(*c, 800), "same display uses common decoder format");
    require(until([&] { return a->take_stream_update(info) && info.codec == VideoCodec::H264; }) && picture(*a, 640),
            "a restricted receiver on another display changes the global codec");
    bool refused = false;
    try { auto d = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0, &info, kVideoCodecHevc); }
    catch (const std::exception&) { refused = true; }
    require(refused, "a new viewer with no global common decoder is refused");
    switch_to(*b, 0, DisplaySwitchCode::Ok);
    require(until([&] { return b->take_stream_update(info) && info.width == 640 &&
                              info.codec == VideoCodec::H264; }) && picture(*b, 640),
            "switch carries viewer decoder capabilities into target subscription");
    require(c->request_keyframe().ok() && picture(*c, 800), "old display continues while restriction follows the connection");
    finish(b);
    require(codec_update(*a, VideoCodec::Hevc) && picture(*a, 640),
            "restriction removal restores the preferred codec on the first display");
    require(codec_update(*c, VideoCodec::Hevc) && picture(*c, 800),
            "restriction removal restores the preferred codec on the other display");
    require(f.left->capture_created == 1 && f.right->capture_created == 1,
            "negotiation and switching keep each display capture alive");
    finish(a); finish(c);
}

void multiuser_quality() {
    TwoDisplays f;
    ServerInfo info;
    auto a = f.fixture.connect(SessionMode::Desktop, kPermissionAll, {}, 0);
    auto b = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 1);
    auto options = [](QuicSession& peer, uint16_t fps, StreamQuality quality) {
        require(peer.request_stream_options({StreamCodecPreference::H264, fps, quality}).ok(), "send quality vote");
        StreamOptionsResult result;
        require(until([&] { return peer.take_stream_options_result(result); }) && result.code == StreamOptionsCode::Ok,
                "host acknowledges quality vote");
    };
    options(*a, 12, StreamQuality::Smooth);
    require(until([&] { return b->take_stream_update(info) && info.framerate == 12; }),
            "FPS vote reaches viewer of another display");
    options(*b, 30, StreamQuality::High);
    require(until([&] { return a->take_stream_update(info) && info.framerate == 12 && info.bitrate > 1000000; }),
            "recent High quality applies while smallest FPS cap remains");
    const auto high_rate = info.bitrate;
    options(*a, 20, StreamQuality::Smooth);
    require(until([&] { return a->take_stream_update(info) && info.framerate == 20 && info.bitrate == high_rate; }),
            "FPS-only change preserves another viewer's newer quality setting");
    options(*a, 20, StreamQuality::Smooth);
    require(until([&] { return a->take_stream_update(info) && info.bitrate < high_rate; }),
            "reselecting previous preset becomes the latest global quality vote");
    options(*b, 30, StreamQuality::High);
    require(until([&] { return a->take_stream_update(info) && info.bitrate == high_rate; }),
            "another viewer can explicitly restore its preferred quality");
    finish(b);
    require(until([&] { return a->take_stream_update(info) && info.framerate == 20 && info.bitrate < high_rate; }),
            "leaving quality owner restores remaining viewer's setting");
    // Custom image quality: percent/50 is the bitrate ratio, and the answer
    // reports the effective percent; preset answers report 0 instead.
    StreamOptions custom_options;
    custom_options.codec = StreamCodecPreference::H264;
    custom_options.max_fps = 20;
    custom_options.quality = StreamQuality::Custom;
    custom_options.quality_percent = 75;
    require(a->request_stream_options(custom_options).ok(), "send custom quality vote");
    StreamOptionsResult custom_result;
    require(until([&] { return a->take_stream_options_result(custom_result); }) &&
                custom_result.code == StreamOptionsCode::Ok &&
                custom_result.quality == StreamQuality::Custom &&
                custom_result.quality_percent == 75,
            "custom quality answer carries the effective percent");
    require(until([&] { return a->take_stream_update(info) && info.framerate == 20 && info.bitrate == high_rate; }),
            "custom 75% maps to the High bitrate ratio");
    custom_options.quality_percent = 25;
    require(a->request_stream_options(custom_options).ok(), "lower custom quality");
    require(until([&] { return a->take_stream_options_result(custom_result); }) &&
                custom_result.code == StreamOptionsCode::Ok &&
                custom_result.quality_percent == 25,
            "lowered custom quality is acknowledged");
    require(until([&] { return a->take_stream_update(info) && info.framerate == 20 && info.bitrate < high_rate; }),
            "custom 25% lowers the bitrate again");
    custom_options.quality = StreamQuality::High;
    custom_options.quality_percent = 0;
    require(a->request_stream_options(custom_options).ok(), "return to a preset after custom quality");
    require(until([&] { return a->take_stream_options_result(custom_result); }) &&
                custom_result.code == StreamOptionsCode::Ok &&
                custom_result.quality == StreamQuality::High && custom_result.quality_percent == 0,
            "a preset answer carries no custom percent");
    require(until([&] { return a->take_stream_update(info) && info.framerate == 20 && info.bitrate == high_rate; }),
            "a preset vote replaces the custom ratio");
    switch_to(*a, 1, DisplaySwitchCode::Ok);
    require(until([&] { return a->take_stream_update(info) && info.width == 800 && info.framerate == 20; }) &&
            picture(*a, 800), "quality participant survives independent display switch");
    finish(a);
}

void global_codec_preferences() {
    TwoDisplays f;
    ServerInfo info;
    const auto open = [&](uint16_t display) {
        return f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, display,
                                 &info, kVideoCodecAll, StreamCodecPreference::Auto);
    };
    auto a = open(0);
    auto b = open(1);
    auto c = open(1);
    require(info.codec == VideoCodec::Hevc && picture(*a, 640) && picture(*b, 800) && picture(*c, 800),
            "Auto starts every display with usable HEVC");
    auto vote = [&](QuicSession& viewer, StreamCodecPreference preference, VideoCodec expected) {
        require(viewer.request_stream_options({preference, 0, StreamQuality::Balanced}).ok(), "send global codec vote");
        StreamOptionsResult answer;
        require(until([&] { return viewer.take_stream_options_result(answer); }) &&
                answer.code == StreamOptionsCode::Ok && answer.codec == expected,
                "vote response reports actual global codec even when preference differs");
    };
    auto changed = [&](QuicSession& viewer, VideoCodec codec) {
        require(codec_update(viewer, codec),
                "global codec announcement reaches another connection");
    };
    vote(*a, StreamCodecPreference::H264, VideoCodec::H264);
    changed(*b, VideoCodec::H264);
    changed(*c, VideoCodec::H264);
    vote(*b, StreamCodecPreference::Hevc, VideoCodec::H264);
    vote(*c, StreamCodecPreference::Hevc, VideoCodec::Hevc);
    changed(*a, VideoCodec::Hevc);
    changed(*b, VideoCodec::Hevc);
    vote(*b, StreamCodecPreference::Auto, VideoCodec::H264);
    changed(*a, VideoCodec::H264);
    changed(*c, VideoCodec::H264);
    switch_to(*a, 1, DisplaySwitchCode::Ok);
    require(picture(*a, 800), "switch preserves the connection's vote and uses the target subscription");
    finish(a);
    changed(*b, VideoCodec::Hevc);
    changed(*c, VideoCodec::Hevc);
    require(picture(*b, 800) && picture(*c, 800), "remaining viewers decode after the winning voter leaves");
    require(f.left->capture_created == 1 && f.right->capture_created == 1,
            "global votes and switch never recreate display capture");
    finish(b); finish(c);
}

void runtime_software_recovery() {
    for (const int scenario : {0, 1, 2}) {
        const auto initial = scenario == 0 ? VideoCodec::H264 : VideoCodec::Hevc;
        TwoDisplays f(initial);
        auto a = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0);
        auto b = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 1,
            nullptr, scenario == 2 ? kVideoCodecHevc : kVideoCodecAll);
        require(picture(*a, 640) && picture(*b, 800), "both hardware displays send initial IDRs");
        f.left->fail_hardware = true;
        require(a->request_keyframe().ok(), "trigger hardware encode failure on a static desktop");
        if (scenario == 2) {
            require(until([&] { return f.left->hardware_errors >= 3; }),
                    "repeat and direct encode failures reach the retry path");
            std::this_thread::sleep_for(500ms);
            require(a->peer_alive() && audio(*a) && f.left->software_created == 0 && f.left->resets == 0,
                    "incompatible decoder vote pauses only video, retaining audio and capture");
            finish(b);
        }
        bool left_announced = false;
        bool right_announced = !b;
        require(until([&] {
            ServerInfo info;
            if (a->take_stream_update(info))
                left_announced = info.codec == VideoCodec::Vp9 &&
                    info.encoder == "deterministic software encoder";
            if (b && b->take_stream_update(info))
                right_announced = info.codec == VideoCodec::Vp9 &&
                    info.encoder == "deterministic test encoder";
            FrameHeader header;
            std::vector<uint8_t> bytes;
            a->receive_frame(header, bytes, 10ms);
            if (b) b->receive_frame(header, bytes, 10ms);
            return left_announced && right_announced;
        }, 5s), "runtime recovery announces the software backend and compatible codec on both connections");
        require(a->request_keyframe().ok() && picture(*a, 640) &&
                    (!b || (b->request_keyframe().ok() && picture(*b, 800))),
                "remaining connections receive new IDRs after fallback");
        require(a->peer_alive() && audio(*a) && (!b || (b->peer_alive() && audio(*b))),
                "runtime encoder fallback keeps remaining connections and audio alive");
        require(f.left->software_created == 1 && f.right->software_created == 0 &&
                    f.left->resets == 0 && f.right->resets == 0,
                "only failed display switches backend and neither capture is rebuilt");
        finish(a); finish(b);
    }
}

// Reuse the existing deterministic media boundary and real QUIC transport.
// No webcam or desktop access is needed for shared-camera negotiation.
void shared_camera_service() {
    Fixture f;
    auto camera_media = std::make_shared<host_test::MediaState>();
    camera_media->moving = true;
    camera_media->capture_fps = 12;
    f.config.settings.allow_camera = true;
    f.config.settings.codec = VideoCodec::Hevc;
    f.config.cameras = [] { return std::vector<CameraDevice>{{1, "test camera", "test-camera-link", true}}; };
    f.config.camera_capture_factory = [camera_media](const CameraDevice&, LUID, uint32_t, std::string*) {
        auto info = host_test::display();
        info.device_name = L"test-camera-link";
        info.width = 320; info.height = 240; info.rect = {0, 0, 320, 240};
        return std::make_unique<host_test::Capture>(camera_media, info);
    };
    f.config.encoder_factory = [camera_media, desktop = f.media](ID3D11Device*, const EncoderConfig& cfg, std::string*) {
        return std::make_unique<host_test::Encoder>(cfg.width == 320 ? camera_media : desktop, cfg);
    };
    const auto open_camera = [](QuicSession& viewer, CameraCode expected = CameraCode::Ok) {
        require(viewer.request_camera_list().ok(), "request shared camera list");
        CameraList list;
        require(until([&] { return viewer.take_camera_list(list); }) && list.cameras.size() == 1,
                "camera enumeration is announced");
        require(viewer.request_camera_start(list.cameras.front().id).ok(), "request shared camera start");
        CameraResult result;
        require(until([&] { return viewer.take_camera_result(result); }, 5s) && result.code == expected,
                "camera start answers with the expected negotiation result");
    };
    const auto camera_frame = [](QuicSession& viewer, VideoCodec codec, bool first = false) {
        bool seen = false;
        return until([&] {
            FrameHeader header;
            std::vector<uint8_t> bytes;
            if (!viewer.receive_camera_frame(header, bytes, 30ms).ok()) return false;
            if (first && !seen) require(header.idr, "first camera picture is a usable IDR");
            seen = true;
            return header.codec == codec && header.width == 320 && header.height == 240 &&
                bytes.size() == 6 && bytes.back() == 20 && (!first || header.idr);
        });
    };
    f.start();
    auto solo = f.connect(SessionMode::Camera, kPermissionCamera, {}, kDisplayAuto,
        nullptr, kVideoCodecAll, StreamCodecPreference::H264);
    open_camera(*solo);
    require(camera_frame(*solo, VideoCodec::H264, true) && f.media->capture_created == 0,
            "camera-only streaming starts without creating a desktop capture");
    StreamOptions solo_options;
    solo_options.codec = StreamCodecPreference::Hevc;
    solo_options.max_fps = 10;
    require(solo->request_stream_options(solo_options).ok(), "change the only camera's codec vote");
    StreamOptionsResult solo_result;
    require(until([&] { return solo->take_stream_options_result(solo_result); }) &&
                solo_result.code == StreamOptionsCode::Ok && solo_result.codec == VideoCodec::Hevc &&
                solo_result.fps == 10 && camera_frame(*solo, VideoCodec::Hevc),
            "a camera-only session can change its actual encoding format");
    finish(solo);
    require(until([&] { return camera_media->capture_destroyed == 1 &&
        camera_media->encoder_created == camera_media->encoder_destroyed; }),
        "camera-only disconnect releases its capture and encoders");
    auto desktop = f.connect();
    require(keyframe(*desktop), "desktop starts before camera negotiation");
    open_camera(*desktop);
    require(camera_frame(*desktop, VideoCodec::Hevc, true), "attached camera uses the desktop connection's vote");
    auto voter = f.connect(SessionMode::Desktop, kPermissionAll, {}, 0, nullptr,
        kVideoCodecAll, StreamCodecPreference::H264);
    auto majority = f.connect(SessionMode::Desktop, kPermissionAll, {}, 0, nullptr,
        kVideoCodecAll, StreamCodecPreference::H264);
    require(codec_update(*desktop, VideoCodec::H264) && camera_frame(*desktop, VideoCodec::H264),
            "two H264 votes beat one HEVC connection with both desktop and camera");
    finish(voter); finish(majority);
    require(codec_update(*desktop, VideoCodec::Hevc) && camera_frame(*desktop, VideoCodec::Hevc),
            "desktop and attached camera restore the remaining connection's codec");

    auto camera_only = f.connect(SessionMode::Camera, kPermissionCamera, {}, kDisplayAuto,
        nullptr, kVideoCodecH264);
    open_camera(*camera_only);
    require(camera_frame(*camera_only, VideoCodec::H264, true) && codec_update(*desktop, VideoCodec::H264),
            "camera-only decoder capabilities constrain desktop and camera together");
    StreamOptions options;
    options.codec = StreamCodecPreference::Hevc;
    options.max_fps = 10;
    options.quality = StreamQuality::Smooth;
    require(camera_only->request_stream_options(options).ok(), "change camera-only video options");
    StreamOptionsResult applied;
    require(until([&] { return camera_only->take_stream_options_result(applied); }) &&
                applied.code == StreamOptionsCode::Ok && applied.codec == VideoCodec::H264 &&
                applied.fps == 10 && applied.quality == StreamQuality::Smooth,
            "camera-only options report the negotiated codec and shared quality/FPS");
    require(camera_only->request_camera_stop().ok(), "stop camera while retaining its options");
    require(codec_update(*desktop, VideoCodec::Hevc), "stopping camera releases its active policy");
    open_camera(*camera_only);
    require(camera_frame(*camera_only, VideoCodec::H264, true) && codec_update(*desktop, VideoCodec::H264),
            "camera can restart on the same connection with accepted options");
    options.max_fps = 60;
    require(camera_only->request_stream_options(options).ok(), "raise camera requested FPS");
    require(until([&] { return camera_only->take_stream_options_result(applied); }) &&
                applied.code == StreamOptionsCode::Ok && applied.fps == 12,
            "the shared encoder respects the camera's negotiated device rate");
    const auto encoders = camera_media->encoder_created.load();
    auto second = f.connect(SessionMode::Camera, kPermissionCamera, {}, kDisplayAuto,
        nullptr, kVideoCodecH264);
    open_camera(*second);
    require(camera_frame(*second, VideoCodec::H264, true) && camera_media->capture_created == 2 &&
                camera_media->encoder_created == encoders,
            "multiple viewers reuse one camera capture and encoder");
    require(camera_only->request_camera_stop().ok(), "stop one camera subscription");
    finish(camera_only);
    require(camera_frame(*second, VideoCodec::H264) && camera_media->capture_destroyed == 1,
            "another camera viewer continues after one leaves");

    auto incompatible = f.connect(SessionMode::Camera, kPermissionCamera, {}, kDisplayAuto,
        nullptr, kVideoCodecAv1);
    open_camera(*incompatible, CameraCode::Failed);
    require(desktop->request_keyframe().ok() && keyframe(*desktop) &&
                camera_frame(*second, VideoCodec::H264),
            "an incompatible camera viewer does not break working streams");
    finish(incompatible);
    require(second->request_camera_stop().ok(), "stop the last H264-only camera viewer");
    require(codec_update(*desktop, VideoCodec::Hevc) && camera_frame(*desktop, VideoCodec::Hevc),
            "stopping camera releases its decoder vote while its connection remains alive");
    finish(second);

    camera_media->fail_hardware = true;
    require(camera_frame(*desktop, VideoCodec::Vp9) && codec_update(*desktop, VideoCodec::Vp9),
            "runtime camera encoder failure falls back to software VP9 and renegotiates the desktop");
    require(camera_media->software_created == 1 && f.media->software_created == 0 &&
                camera_media->resets == 0 && f.media->resets == 0,
            "only the failed camera switches backend without resetting capture");
    f.host->set_permissions(kPermissionAll & ~kPermissionCamera);
    require(until([&] { return camera_media->capture_destroyed == 2; }),
            "revoking camera permission releases the last camera capture");
    require(desktop->request_keyframe().ok() && keyframe(*desktop) && audio(*desktop),
            "desktop and audio remain usable after camera revocation");
    require(camera_media->encoder_created == camera_media->encoder_destroyed && camera_media->wrong_thread == 0,
            "all camera resources are released on their owning service thread");
    finish(desktop);
}

// A camera opens on the desktop connection and shares its codec group. A
// camera that can only supply 4:2:0 must renegotiate the desktop instead of
// leaving one source at 4:4:4; closing the camera restores full color.
void shared_camera_full_color() {
    Fixture f;
    f.media->moving = true;
    f.media->original_bgra = true;
    f.config.settings.allow_camera = true;
    f.config.settings.codec = VideoCodec::Vp9;
    auto camera_media = std::make_shared<host_test::MediaState>();
    camera_media->moving = true;
    camera_media->capture_fps = 12;
    f.config.cameras = [] { return std::vector<CameraDevice>{{1, "test camera", "test-camera-link", true}}; };
    f.config.camera_capture_factory = [camera_media](const CameraDevice&, LUID, uint32_t, std::string*) {
        auto info = host_test::display();
        info.device_name = L"test-camera-link";
        info.width = 320; info.height = 240; info.rect = {0, 0, 320, 240};
        return std::make_unique<host_test::Capture>(camera_media, info);
    };
    f.config.encoder_factory = [camera_media, desktop = f.media](ID3D11Device*, const EncoderConfig& cfg, std::string*) {
        return std::make_unique<host_test::Encoder>(cfg.width == 320 ? camera_media : desktop, cfg);
    };
    const auto desktop_frame = [](QuicSession& viewer, VideoChroma chroma) {
        return until([&] {
            FrameHeader header;
            std::vector<uint8_t> bytes;
            if (!viewer.receive_frame(header, bytes, 50ms).ok()) return false;
            return !bytes.empty() && header.codec == VideoCodec::Vp9 && header.chroma == chroma;
        });
    };
    const auto camera_frame = [](QuicSession& viewer, VideoChroma chroma) {
        return until([&] {
            FrameHeader header;
            std::vector<uint8_t> bytes;
            if (!viewer.receive_camera_frame(header, bytes, 30ms).ok()) return false;
            return !bytes.empty() && header.codec == VideoCodec::Vp9 && header.width == 320 &&
                header.chroma == chroma;
        });
    };
    f.start();
    auto desktop = f.connect(SessionMode::Desktop, kPermissionAll, {}, kDisplayAuto, nullptr,
        kVideoCodecAll, StreamCodecPreference::Vp9, kVideoCodecVp9, VideoChroma::Yuv444);
    require(desktop_frame(*desktop, VideoChroma::Yuv444),
            "a full-color VP9 connection receives 4:4:4");
    require(desktop->request_camera_list().ok(), "request camera list");
    CameraList list;
    require(until([&] { return desktop->take_camera_list(list); }) && list.cameras.size() == 1,
            "camera enumeration is announced");
    require(desktop->request_camera_start(list.cameras.front().id).ok(),
            "start the 4:2:0-only camera");
    CameraResult started;
    require(until([&] { return desktop->take_camera_result(started); }, 5s) &&
                started.code == CameraCode::Ok,
            "camera start renegotiates the shared format");
    require(camera_frame(*desktop, VideoChroma::Yuv420) &&
                desktop_frame(*desktop, VideoChroma::Yuv420),
            "camera and desktop both stream 4:2:0 while the camera is open");
    require(desktop->request_camera_stop().ok(), "stop the 4:2:0-only camera");
    require(desktop_frame(*desktop, VideoChroma::Yuv444),
            "closing the camera restores the desktop's full-color format");
    finish(desktop);
    require(until([&] { return camera_media->capture_destroyed == 1 &&
                camera_media->encoder_created == camera_media->encoder_destroyed; }),
            "the camera pipeline is released on its service thread");
}

void operator_connection_management() {
    Fixture f;
    f.config.settings.max_viewers = 4;
    std::mutex chat_mutex;
    std::map<uint64_t, std::string> received;
    f.config.viewer_chat_message = [&](uint64_t id, const std::string& text) {
        std::lock_guard lock(chat_mutex); received[id] = text;
    };
    f.start();
    auto a = f.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput);
    auto viewers = f.host->viewers();
    require(viewers.size() == 1 && viewers.front().id && viewers.front().mode == SessionMode::Desktop,
            "admitted desktop has a stable operator ID and session mode");
    const auto aid = viewers.front().id;
    auto b = f.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput);
    viewers = f.host->viewers();
    require(viewers.size() == 2 && viewers.back().id != aid, "concurrent viewers have distinct IDs");
    const auto bid = viewers.back().id;
    auto files = f.connect(SessionMode::FileTransfer, kPermissionFileTransfer);
    viewers = f.host->viewers();
    require(viewers.size() == 3 && viewers.back().mode == SessionMode::FileTransfer,
            "the operator list includes files-only sessions");
    const auto fid = viewers.back().id;
    require(a->send_chat("from A").ok() && b->send_chat("from B").ok() && files->send_chat("from files").ok(),
            "each session sends a chat message");
    require(until([&] {
        std::lock_guard lock(chat_mutex);
        return received[aid] == "from A" && received[bid] == "from B" && received[fid] == "from files";
    }), "incoming chats identify the actual sender across concurrent session modes");
    const auto chat = [](QuicSession& viewer, const std::string& expected) {
        std::string text;
        return until([&] { return viewer.take_chat(text); }) && text == expected;
    };
    require(f.host->send_chat(aid, "only A") && chat(*a, "only A"),
            "reply to an older viewer despite a different most-recent connection");
    std::string other;
    require(!b->take_chat(other) && !files->take_chat(other), "targeted reply never appears in other conversations");
    require(f.host->send_chat(fid, "only files") && chat(*files, "only files"), "files-only sessions receive operator replies");
    require(f.host->set_permissions(aid, kPermissionAll & ~(kPermissionInput | kPermissionClipboard | kPermissionAudio)),
            "revoke permissions for the selected older connection");
    require(until([&] { return !(a->permissions() & (kPermissionAudio | kPermissionClipboard)); }) &&
                (b->permissions() & (kPermissionAudio | kPermissionClipboard)) == (kPermissionAudio | kPermissionClipboard),
            "selected permission changes leave another viewer's grant unchanged");
    require(f.host->set_permissions(aid, kPermissionAll) &&
                until([&] { return (a->permissions() & kPermissionAudio) != 0; }) && !(a->permissions() & kPermissionInput),
            "restoring selected permissions stays within the original approved ceiling");

    const auto path = f.root / "operator-target.txt";
    const std::string content = "only the selected connection receives these bytes";
    { std::ofstream output(path, std::ios::binary); output << content; }
    std::string error;
    require(f.host->start_file_download(bid, path.string(), &error), "queue a file for a specific desktop viewer");
    FileOffer offer;
    require(until([&] { return b->take_file_offer(offer); }), "only the selected viewer receives the file offer");
    FileOffer unrelated;
    require(!a->take_file_offer(unrelated) && !files->take_file_offer(unrelated), "file offer is not routed to the latest viewer");
    require(b->send_file_answer(offer.transfer_id, FileCode::Ok, 0).ok(), "selected viewer accepts its file");
    std::string transferred;
    require(until([&] {
        FileChunk chunk;
        if (b->receive_file_chunk(chunk, 20ms).ok()) {
            require(chunk.transfer_id == offer.transfer_id && chunk.offset == transferred.size(), "target file offsets are contiguous");
            transferred.append(reinterpret_cast<const char*>(chunk.data.data()), chunk.data.size());
        }
        return transferred.size() == content.size();
    }) && transferred == content, "targeted file content arrives intact");
    require(b->send_file_result(offer.transfer_id, FileCode::Ok, transferred.size()).ok(), "selected viewer completes the download");

    require(f.host->disconnect_viewer(aid), "disconnect one selected viewer without stopping the listener");
    require(until([&] { return !a->peer_alive(); }, 4s), "selected viewer is disconnected");
    a.reset();
    require(b->peer_alive() && files->peer_alive() && f.host->running() &&
                f.host->send_chat(bid, "B stays") && chat(*b, "B stays"),
            "other viewers and the listener remain usable after targeted disconnect");
    auto newcomer = f.connect(SessionMode::Terminal, kPermissionTerminal);
    viewers = f.host->viewers();
    const auto nid = viewers.back().id;
    require(nid != aid && nid != bid && nid != fid && viewers.back().mode == SessionMode::Terminal,
            "a replacement connection gets a new ID and the freed admission slot");
    require(!f.host->send_chat(aid, "stale") && !f.host->set_permissions(aid, 0) &&
                !f.host->start_file_download(aid, path.string(), &error) && !f.host->disconnect_viewer(aid),
            "all stale-ID actions fail without retargeting the replacement viewer");
    require(f.host->send_chat(nid, "terminal target") && chat(*newcomer, "terminal target") &&
                newcomer->send_chat("terminal response").ok(), "control-only sessions support targeted two-way chat");
    require(until([&] { std::lock_guard lock(chat_mutex); return received[nid] == "terminal response"; }),
            "control-only chat callback retains the connection ID");
    finish(newcomer); finish(files); finish(b);

    Fixture single;
    single.config.settings.max_viewers = 1;
    single.start();
    auto old = single.connect(SessionMode::FileTransfer, kPermissionFileTransfer);
    const auto oldid = single.host->viewers().front().id;
    require(single.host->start_file_download(oldid, path.string(), &error),
            "queue a file immediately before ending a sequential session");
    require(single.host->disconnect_viewer(oldid) && until([&] { return !old->peer_alive(); }, 4s),
            "targeted disconnect also works on the sequential listener");
    old.reset();
    require(until([&] { return single.host->status().state == HostState::Listening; }),
            "sequential listener returns to listening after a local disconnect");
    auto next = single.connect(SessionMode::FileTransfer, kPermissionFileTransfer);
    const auto newid = single.host->viewers().front().id;
    require(newid != oldid && newid != aid && !single.host->send_chat(oldid, "stale sequential"),
            "IDs are not reused across sequential sessions or different host instances");
    require(single.host->send_chat(newid, "fresh sequential") && chat(*next, "fresh sequential"),
            "next sequential viewer receives only its own queued messages");
    require(!until([&] { return next->take_file_offer(unrelated); }, 200ms),
            "queued operator files never cross into the next sequential session");
    finish(next);
}

void service_connection_management() {
    host::ServiceControlServer control;
    Fixture f;
    f.config.service_approval = true;
    f.config.settings.auth_mode = HostAuthMode::Click;
    f.config.settings.password_hash.clear();
    f.config.approve_client = [&](const ClientRequest& request) { return control.approve(request); };
    f.config.viewer_chat_message = [&](uint64_t id, const std::string& text) { control.receive_chat(id, text); };
    f.start();
    const auto pipe = L"\\\\.\\pipe\\chast-control-test-" + std::to_wstring(GetCurrentProcessId());
    std::string error;
    require(control.start_for_test(*f.host, pipe, &error, [] {
        return host::ServiceRegistrationInfo{"service-device", true};
    }), "start a logon-restricted local management pipe");
    host::ServiceControlClient client;
    client.start_for_test(pipe, GetCurrentProcessId());
    require(until([&] { return client.connected(); }), "mutual process and logon identity validation connects the manager");
    const auto information = client.information();
    require(information.device_id == "service-device" && information.registration_enabled &&
                !information.fingerprint.empty() && information.fingerprint == f.host->status().fingerprint &&
                information.auth_mode == HostAuthMode::Click && !information.password_configured && !information.two_factor_enabled,
            "manager receives public identity and effective authentication state from the running host");
    DWORD current_session = 0;
    require(ProcessIdToSessionId(GetCurrentProcessId(), &current_session),
            "read the current process session for broker identity validation");
    require(information.runtime_id == f.host->runtime_id() &&
                information.worker_session_id == current_session &&
                information.worker_pid != 0 && information.worker_created != 0,
            "broker binds the tray to the current host runtime, session, worker PID and creation time");
    require(client.request_cleanup_retry() && until([&] { return client.connected(); }),
            "broker accepts a cleanup retry request without exposing a journal handle");
    const auto recovery_action = client.request_cleanup_adjudication(
        "0123456789abcdef0123456789abcdef", "unused", std::vector<uint8_t>(kHelloNonceBytes, 1),
        std::vector<uint8_t>{1, 2, 3}, std::vector<uint8_t>(kTicketProofHostNonceSize, 2),
        std::vector<uint8_t>(kTicketProofSize, 3));
    require(recovery_action != 0 && until([&] {
        const auto notices = client.take_notices();
        return std::any_of(notices.begin(), notices.end(), [&](const auto& notice) {
            return notice.id == recovery_action && !notice.incoming &&
                notice.text == "trusted recovery authorization is unavailable";
        });
    }), "broker decodes a recovery adjudication request and reports the worker's safe refusal when no durable coordinator is configured");
    auto actions = client.actions();
    auto declined = std::async(std::launch::async, [&] {
        try { auto viewer = f.connect(SessionMode::FileTransfer, kPermissionFileTransfer); return false; }
        catch (const std::exception&) { return true; }
    });
    require(until([&] { return client.approvals().size() == 1; }), "manager receives a request it may decline");
    const auto denied_id = client.approvals().front().id;
    require(client.answer(denied_id, false, 0) && declined.get(), "local refusal rejects the waiting QUIC connection");
    require(until([&] { return client.approvals().empty(); }) && !client.answer(denied_id, true, kPermissionAll),
            "completed approval IDs cannot be reused to admit a different viewer");
    const auto connect_approved = [&] {
        auto waiting = std::async(std::launch::async, [&] { return f.connect(SessionMode::FileTransfer, kPermissionFileTransfer); });
        require(until([&] { return client.approvals().size() == 1; }), "service Click publishes a pending request without sharing credentials");
        const auto request = client.approvals().front();
        require(request.mode == SessionMode::FileTransfer && request.permissions == kPermissionFileTransfer &&
                    client.answer(request.id, true, kPermissionAll), "local approval retains the request's permission ceiling");
        auto viewer = waiting.get();
        require(viewer->permissions() == kPermissionFileTransfer, "approved files-only connection cannot gain desktop permissions");
        return viewer;
    };
    auto a = connect_approved();
    require(until([&] { return actions.viewers().size() == 1; }), "service manager lists admitted connections");
    const auto aid = actions.viewers().front().id;
    auto b = connect_approved();
    require(until([&] { return actions.viewers().size() == 2; }), "service manager lists both clients independently");
    const auto bid = actions.viewers().back().id;
    require(actions.chat(aid, "target A through IPC"), "queue a chat for the older service connection");
    std::string chat;
    require(until([&] { return a->take_chat(chat); }) && chat == "target A through IPC" && !b->take_chat(chat),
            "pipe dispatch routes chat only to the explicit target");
    require(b->send_chat("B replies through IPC").ok(), "viewer sends a reply to the local service manager");
    require(until([&] {
        for (const auto& notice : client.take_notices())
            if (notice.incoming && notice.id == bid && notice.text == "B replies through IPC") return true;
        return false;
    }), "service chat events retain sender identity");
    require(actions.permissions(aid, 0) && until([&] { return a->permissions() == 0; }),
            "local service manager revokes the selected connection's permissions");
    require(b->permissions() == kPermissionFileTransfer, "permission changes preserve the other connection");
    require(actions.permissions(aid, kPermissionAll) && until([&] { return a->permissions() == kPermissionFileTransfer; }),
            "service permission restoration cannot exceed admission");
    const auto path = f.root / "operator-service.txt";
    const std::string content = "file opened under the authenticated operator token";
    { std::ofstream output(path, std::ios::binary); output << content; }
    require(actions.file(bid, path.string(), &error), "queue a user-authorized file through the service pipe");
    FileOffer offer;
    require(until([&] { return b->take_file_offer(offer); }), "service hashes the operator file under the caller token");
    require(b->send_file_answer(offer.transfer_id, FileCode::Ok, 0).ok(), "viewer accepts the service file");
    std::string received;
    require(until([&] {
        FileChunk chunk;
        if (b->receive_file_chunk(chunk, 20ms).ok()) {
            require(chunk.transfer_id == offer.transfer_id && chunk.offset == received.size(), "service file offsets remain contiguous");
            received.append(reinterpret_cast<const char*>(chunk.data.data()), chunk.data.size());
        }
        return received.size() == content.size();
    }) && received == content, "service reopens the file with the operator token and delivers intact bytes");
    require(b->send_file_result(offer.transfer_id, FileCode::Ok, received.size()).ok(), "service file completes");
    FileOffer unrelated;
    require(!a->take_file_offer(unrelated), "service file never reaches the other viewer");
    require(actions.disconnect(aid) && until([&] { return !a->peer_alive(); }), "service manager disconnects the explicit target");
    a.reset();
    require(b->peer_alive() && f.host->running(), "other viewer and host survive operator disconnect");

    control.stop();
    require(until([&] { return !client.connected(); }), "a lost service endpoint disables local actions");
    require(client.information().device_id.empty() && client.information().fingerprint.empty(),
            "endpoint loss clears stale service identity");
    require(!actions.chat(bid, "offline"), "an offline service action is rejected");
    require(control.start_for_test(*f.host, pipe, &error, [] {
        return host::ServiceRegistrationInfo{"restarted-device", false};
    }), "restart the endpoint with a new worker-instance identity");
    require(until([&] { return client.connected() && actions.viewers().size() == 1; }), "manager reconnects after the endpoint restarts");
    require(client.information().device_id == "restarted-device" && !client.information().registration_enabled,
            "reconnected manager replaces the previous registration snapshot");
    const auto fresh = actions.viewers().front().id;
    require(fresh != bid && !actions.chat(bid, "stale after restart") && !actions.disconnect(bid),
            "old UI IDs never target a new worker even when remote numeric IDs are identical");
    require(actions.chat(fresh, "fresh target") && until([&] { return b->take_chat(chat); }) && chat == "fresh target",
            "fresh service selection works after restart");
    finish(b);
    auto abandoned = std::async(std::launch::async, [&] {
        try { auto viewer = f.connect(SessionMode::FileTransfer, kPermissionFileTransfer); return false; }
        catch (const std::exception&) { return true; }
    });
    require(until([&] { return client.approvals().size() == 1; }), "another request waits for its local operator");
    client.stop();
    require(abandoned.get(), "closing the local manager cancels outstanding approval instead of admitting the viewer");
    host::ServiceControlClient untrusted;
    untrusted.start_for_test(pipe, GetCurrentProcessId() + 1);
    require(!until([&] { return untrusted.connected(); }, 500ms), "manager refuses a pipe owned by an unexpected process");
    untrusted.stop();
    host::ServiceControlClient forged_service;
    forged_service.start_for_test(pipe, 0);
    require(!until([&] { return forged_service.connected(); }, 500ms),
            "production identity checks reject a user-owned pipe impersonating the SYSTEM service");
    forged_service.stop();
    control.stop();
    require(control.start_for_test(*f.host, pipe, &error), "service approval starts without a connected operator");
    auto missing = std::async(std::launch::async, [&] {
        try { auto viewer = f.connect(SessionMode::FileTransfer, kPermissionFileTransfer); return false; }
        catch (const std::exception&) { return true; }
    });
    require(missing.get(), "service Click refuses the viewer when no authenticated local operator is present");
    control.stop();

    struct RawBrokerResponse {
        bool success = false;
        std::string epoch, grant, runtime, device_id, fingerprint, failure;
        uint32_t session = 0, pid = 0;
        uint64_t created = 0;
    };
    struct RawBrokerWriter {
        std::vector<uint8_t> bytes;
        void number(uint64_t value) {
            for (unsigned i = 0; i < 8; ++i)
                bytes.push_back(static_cast<uint8_t>(value >> (8 * i)));
        }
        void text(const std::string& value) {
            number(value.size());
            bytes.insert(bytes.end(), value.begin(), value.end());
        }
    };
    struct RawBrokerReader {
        const std::vector<uint8_t>& bytes;
        size_t at = 0;
        bool ok = true;
        uint64_t number() {
            if (bytes.size() - at < 8) {
                ok = false;
                return 0;
            }
            uint64_t value = 0;
            for (unsigned i = 0; i < 8; ++i)
                value |= uint64_t(bytes[at++]) << (8 * i);
            return value;
        }
        std::string text(size_t limit = 4096) {
            const auto size = number();
            if (!ok || size > limit || size > bytes.size() - at) {
                ok = false;
                return {};
            }
            std::string value(reinterpret_cast<const char*>(bytes.data() + at),
                              static_cast<size_t>(size));
            at += static_cast<size_t>(size);
            return value;
        }
    };
    struct RawBrokerRequest {
        uint32_t command = 0;
        std::string client_nonce, broker_token;
        uint64_t sequence = 0;
        std::string host_id, fingerprint, runtime, epoch;
        uint32_t session = 0, pid = 0;
        uint64_t created = 0;
    };
    const auto encode_raw_request = [](const RawBrokerRequest& request) {
        RawBrokerWriter out;
        out.number(0x314d4343); out.number(3); out.number(request.command);
        out.text(request.client_nonce); out.text(request.broker_token); out.number(request.sequence);
        out.text(request.host_id); out.text(request.fingerprint); out.text(request.runtime);
        out.number(request.session); out.number(request.pid); out.number(request.created);
        out.text(request.epoch); out.number(0); out.number(0); out.number(0); out.number(0); out.text({});
        return out.bytes;
    };
    const auto decode_raw_response = [](const std::vector<uint8_t>& bytes, RawBrokerResponse* response) {
        RawBrokerReader in{bytes};
        if (in.number() != 0x314d4343 || in.number() != 3) return false;
        response->success = in.number() != 0;
        response->epoch = in.text(32); response->grant = in.text(32); response->runtime = in.text(32);
        response->session = static_cast<uint32_t>(in.number());
        response->pid = static_cast<uint32_t>(in.number()); response->created = in.number();
        response->failure = in.text(); response->device_id = in.text(128); response->fingerprint = in.text(128);
        return in.ok;
    };
    const auto raw_exchange = [&](const RawBrokerRequest& request, RawBrokerResponse* response,
                                  bool acknowledge = true) {
        const auto raw_fail = [](const char* where) {
            std::fprintf(stderr, "raw broker exchange failed at %s: %lu\n", where,
                         static_cast<unsigned long>(GetLastError()));
            return false;
        };
        HANDLE pipe_handle = INVALID_HANDLE_VALUE;
        for (;;) {
            pipe_handle = CreateFileW(pipe.c_str(),
                                      FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES |
                                          FILE_WRITE_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE,
                                      0, nullptr,
                                      OPEN_EXISTING,
                                      FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IMPERSONATION,
                                      nullptr);
            if (pipe_handle != INVALID_HANDLE_VALUE) break;
            if (GetLastError() != ERROR_PIPE_BUSY || !WaitNamedPipeW(pipe.c_str(), 2000)) return raw_fail("open");
        }
        DWORD mode = PIPE_READMODE_MESSAGE;
        if (!SetNamedPipeHandleState(pipe_handle, &mode, nullptr, nullptr)) {
            CloseHandle(pipe_handle); return raw_fail("mode");
        }
        const auto raw_io = [&](std::vector<uint8_t>& bytes, bool write) {
            HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!event) return false;
            OVERLAPPED overlapped{}; overlapped.hEvent = event;
            DWORD transferred = 0;
            const BOOL complete = write
                ? WriteFile(pipe_handle, bytes.data(), static_cast<DWORD>(bytes.size()), &transferred, &overlapped)
                : ReadFile(pipe_handle, bytes.data(), static_cast<DWORD>(bytes.size()), &transferred, &overlapped);
            bool ok = complete != FALSE;
            if (!ok && GetLastError() == ERROR_IO_PENDING &&
                WaitForSingleObject(event, 2000) == WAIT_OBJECT_0) {
                ok = GetOverlappedResult(pipe_handle, &overlapped, &transferred, FALSE) != FALSE;
            }
            if (!ok) {
                const auto failure = GetLastError();
                CancelIoEx(pipe_handle, &overlapped);
                GetOverlappedResult(pipe_handle, &overlapped, &transferred, TRUE);
                SetLastError(failure);
            }
            CloseHandle(event);
            bytes.resize(transferred);
            return ok;
        };
        const auto bytes = encode_raw_request(request);
        auto request_bytes = bytes;
        if (!raw_io(request_bytes, true)) {
            CloseHandle(pipe_handle); return raw_fail("write");
        }
        std::vector<uint8_t> reply(512 * 1024);
        if (!raw_io(reply, false)) { CloseHandle(pipe_handle); return raw_fail("read-reply"); }
        if (!acknowledge) {
            CloseHandle(pipe_handle);
            if (!decode_raw_response(reply, response)) return raw_fail("decode-dropped");
            return true;
        }
        RawBrokerWriter acknowledgement;
        acknowledgement.number(0x314d4343);
        auto acknowledgement_bytes = acknowledgement.bytes;
        const bool acknowledged = raw_io(acknowledgement_bytes, true);
        if (!acknowledged) { CloseHandle(pipe_handle); return raw_fail("ack"); }
        CloseHandle(pipe_handle);
        if (!decode_raw_response(reply, response)) return raw_fail("decode");
        return true;
    };
    const auto authenticated = [](const RawBrokerResponse& grant, const std::string& nonce,
                                  uint64_t sequence, uint32_t command = 0) {
        RawBrokerRequest request;
        request.command = command; request.client_nonce = nonce; request.broker_token = grant.grant;
        request.sequence = sequence; request.host_id = grant.device_id; request.fingerprint = grant.fingerprint;
        request.runtime = grant.runtime; request.epoch = grant.epoch;
        request.session = grant.session; request.pid = grant.pid; request.created = grant.created;
        return request;
    };
    require(control.start_for_test(*f.host, pipe, &error, [] {
        return host::ServiceRegistrationInfo{"broker-protocol-device", true};
    }), "restart the endpoint for raw broker protocol coverage");
    const std::string nonce = "0123456789abcdef0123456789abc001";
    RawBrokerResponse grant;
    require(raw_exchange(RawBrokerRequest{0, nonce}, &grant) && grant.success &&
                grant.grant.size() == 32 && grant.epoch.size() == 32,
            "raw broker poll receives a one-time authorization grant");
    RawBrokerResponse reused_nonce;
    require(raw_exchange(RawBrokerRequest{0, nonce}, &reused_nonce) && !reused_nonce.success &&
                reused_nonce.grant.empty(),
            "broker rejects reuse of an authorization nonce");
    RawBrokerResponse skipped;
    require(raw_exchange(authenticated(grant, nonce, 2), &skipped) && !skipped.success && skipped.grant.empty(),
            "broker rejects a request sequence gap without consuming the grant");
    RawBrokerResponse first_request;
    require(raw_exchange(authenticated(grant, nonce, 1), &first_request) && first_request.success,
            "broker accepts the next sequence after a rejected gap");
    RawBrokerResponse replay;
    require(raw_exchange(authenticated(grant, nonce, 1), &replay) && !replay.success,
            "broker rejects replay of an already accepted request");
    RawBrokerResponse second_request;
    require(raw_exchange(authenticated(grant, nonce, 2), &second_request) && second_request.success,
            "broker advances the sequence only once per accepted request");
    RawBrokerResponse dropped_ack;
    require(raw_exchange(authenticated(grant, nonce, 3, 6), &dropped_ack, false) && dropped_ack.success,
            "broker executes a request before a client acknowledgement is lost");
    RawBrokerResponse after_dropped_ack;
    require(raw_exchange(authenticated(grant, nonce, 4, 6), &after_dropped_ack) && after_dropped_ack.success,
            "broker continues after a lost client acknowledgement");

    control.stop();
    require(control.start_for_test(*f.host, pipe, &error, [] {
        return host::ServiceRegistrationInfo{"broker-protocol-device", true};
    }), "restart the broker worker instance for stale-grant coverage");
    RawBrokerResponse stale;
    require(raw_exchange(authenticated(grant, nonce, 5), &stale) && !stale.success,
            "broker rejects a grant from the previous worker epoch");
    RawBrokerResponse fresh_grant;
    const std::string fresh_nonce = "fedcba9876543210fedcba9876543210";
    require(raw_exchange(RawBrokerRequest{0, fresh_nonce}, &fresh_grant) && fresh_grant.success &&
                fresh_grant.grant != grant.grant && fresh_grant.epoch != grant.epoch,
            "broker issues fresh identity after worker restart");
    control.stop();
}

void application_latency() {
    Fixture f;
    f.config.settings.max_viewers = 1;
    f.config.adaptive_bitrate = true;
    f.config.adaptive_fps = true;
    f.start();
    ServerInfo info;
    auto viewer = f.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0, &info);
    require(info.framerate == 15 && keyframe(*viewer), "adaptive session begins at RustDesk initial FPS");
    require(viewer->send_latency_probe().ok() && until([&] { return viewer->latency().replies > 0; }),
            "client clock synchronization still works with reverse QoS probes");
    require(until([&] { return f.host->status().stats.qos_probe_replies >= 4; }, 6s),
            "host measures authenticated application round trips");
    require(until([&] { return viewer->take_stream_update(info) && info.framerate > 15; }),
            "good application replies raise shared FPS on a static desktop");
    const auto idle = f.host->status().stats;
    require(idle.repeats > 0 && idle.video_pending_frames == 0,
            "static refinements are best effort and claim no delivery-window credit");
    finish(viewer);
}

void video_backpressure() {
    Fixture f;
    f.config.settings.max_viewers = 1;
    f.config.adaptive_bitrate = true;
    f.config.adaptive_fps = true;
    f.media->moving = true;
    f.start();
    auto viewer = f.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput);
    require(keyframe(*viewer), "moving video begins with an IDR");
    require(until([&] {
        const auto stats = f.host->status().stats;
        return stats.qos_probe_replies >= 4 && stats.video_pending_ms > 2000 && stats.framerate <= 5;
    }, 7s), "unconsumed video throttles shared QoS while control probes still return");
    const auto blocked = f.host->status().stats;
    require(blocked.video_pending_frames > 0 && blocked.video_pending_frames <= 60 && blocked.encoded < 60,
            "a stalled application has a bounded delivery window");
    require(viewer->send_latency_probe().ok() && until([&] { return viewer->latency().replies > 0; }),
            "clock synchronization remains responsive during video backpressure");
    uint64_t expected = 1;
    unsigned pictures = 0;
    bool fresh_idr = false;
    require(until([&] {
        FrameHeader header;
        std::vector<uint8_t> bytes;
        if (viewer->receive_frame(header, bytes, 50ms).ok()) {
            require(header.seq == expected++, "resumed video retains contiguous transport sequences");
            ++pictures;
            fresh_idr |= header.idr;
        }
        const auto stats = f.host->status().stats;
        return fresh_idr && pictures > blocked.video_pending_frames && stats.video_receipts > blocked.video_receipts &&
               stats.video_pending_ms < 500 && stats.framerate > 5;
    }, 12s), "consumption resumes at a fresh IDR and shared FPS recovers");
    require(f.media->capture_created == 1 && f.media->encoder_created == 1,
            "network recovery preserves the shared capture and encoder");
    finish(viewer);
}

void sender_queue_freshness() {
    Fixture f;
    f.config.settings.max_viewers = 1;
    f.media->moving = true;
    auto paused = std::make_shared<std::atomic<bool>>(false);
    auto resume = std::make_shared<std::atomic<bool>>(false);
    f.config.packet = [paused, resume](const FrameHeader&, const uint8_t*, size_t) {
        if (paused->exchange(true)) return;
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (!resume->load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(5ms);
    };
    f.start();
    auto viewer = f.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput);
    require(until([&] { return paused->load(); }), "pause the sender after its first delivered packet");
    std::this_thread::sleep_for(400ms);
    resume->store(true);
    require(keyframe(*viewer), "consume the initial video receipt after the sender pause");
    require(until([&] {
        FrameHeader header;
        std::vector<uint8_t> bytes;
        viewer->receive_frame(header, bytes, 20ms);
        const auto stats = f.host->status().stats;
        return stats.video_age_resyncs > 0 && stats.video_expired_frames > 0;
    }), "host status exposes expired local frames and age-triggered recovery");
    require(f.host->status().stats.video_max_queue_wait_ms <= 250,
            "delivered local queue waiting stays within its age budget");
    require(f.media->encoder_created == 1, "sender age recovery retains the shared encoder");
    finish(viewer);
}

void slow_viewer_independent_display() {
    TwoDisplays f;
    f.left->moving = f.right->moving = true;
    auto slow = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0);
    auto fast = f.fixture.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 1);
    require(picture(*slow, 640) && picture(*fast, 800), "viewers start on independent moving displays");
    const auto end = std::chrono::steady_clock::now() + 2500ms;
    unsigned received = 0;
    while (std::chrono::steady_clock::now() < end) {
        FrameHeader header;
        std::vector<uint8_t> bytes;
        if (fast->receive_frame(header, bytes, 100ms).ok()) {
            require(header.width == 800, "healthy viewer stays on its selected display");
            ++received;
        }
    }
    require(received >= 20, "stalled viewer does not block another display's video delivery");
    const auto before_switch = std::chrono::steady_clock::now();
    switch_to(*slow, 1, DisplaySwitchCode::Ok);
    require(std::chrono::steady_clock::now() - before_switch < 1s,
            "stalled viewer can switch displays without waiting for its video queue");
    require(picture(*slow, 800) && picture(*fast, 800), "both subscriptions resume on the shared target");
    require(f.right->capture_created == 1 && f.right->encoder_created == 1,
            "slow viewer switch reuses the existing target pipeline");
    finish(slow);
    require(picture(*fast, 800), "healthy viewer continues after slow viewer leaves");
    finish(fast);
}

// Explicit opt-in: captures the local display but injects no input and never
// changes modes, privacy, login state or topology. The normal suite stays
// deterministic and does not need a GPU or interactive desktop.
void hardware_shared_display(bool automatic = false) {
    Fixture f;
    f.config.adaptive_bitrate = true;
    f.config.adaptive_fps = true;
    HostServerConfig defaults;
    std::atomic<unsigned> captures{0}, encoders{0};
    f.config.displays = defaults.displays;
    f.config.follow_desktop = defaults.follow_desktop;
    f.config.desktop_status = defaults.desktop_status;
    f.config.capture_factory = [&](const DisplayInfo& display, const CaptureConfig& cfg, std::string* error) {
        ++captures;
        return defaults.capture_factory(display, cfg, error);
    };
    f.config.encoder_factory = [&](ID3D11Device* device, const EncoderConfig& cfg, std::string* error) {
        ++encoders;
        return defaults.encoder_factory(device, cfg, error);
    };
    f.start();
    ComPtr<ID3D11Device> a_device, b_device;
    auto device = [](ComPtr<ID3D11Device>& result) {
        require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                    D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                    result.put(), nullptr, nullptr)), "create viewer GPU device");
    };
    device(a_device); device(b_device);
    const auto a_codecs = supported_decoder_codecs(a_device.get());
    const auto b_codecs = supported_decoder_codecs(b_device.get());
    require(a_codecs != 0 && b_codecs != 0, "probe actual NV12 hardware decoder capabilities");
    ServerInfo a_info, b_info;
    const auto preference = automatic ? StreamCodecPreference::Auto : StreamCodecPreference::H264;
    auto a = f.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, kDisplayAuto, &a_info, a_codecs, preference);
    auto b = f.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, kDisplayAuto, &b_info, b_codecs, preference);
    require((a_codecs & video_codec_bit(a_info.codec)) && (b_codecs & video_codec_bit(b_info.codec)),
            "Hello chooses a codec each actual viewer GPU can decode");
    std::string error;
    unsigned a_pictures = 0, b_pictures = 0;
    DecoderConfig cfg;
    cfg.codec = a_info.codec;
    cfg.d3d11_device = a_device.get();
    cfg.gpu_handler = [&](const GpuFrame&) { ++a_pictures; return Error::success(); };
    auto a_decoder = create_decoder(cfg, &error);
    cfg.codec = b_info.codec;
    cfg.d3d11_device = b_device.get();
    cfg.gpu_handler = [&](const GpuFrame&) { ++b_pictures; return Error::success(); };
    auto b_decoder = create_decoder(cfg, &error);
    require(a_decoder && b_decoder, "open two independent hardware-stream decoders");
    auto decode = [&](QuicSession& viewer, IVideoDecoder& decoder, unsigned& pictures, unsigned count,
                      std::optional<uint32_t> expected_stream = {}) {
        const auto target = pictures + count;
        const auto deadline = std::chrono::steady_clock::now() + 8s;
        while (pictures < target && std::chrono::steady_clock::now() < deadline) {
            FrameHeader header;
            std::vector<uint8_t> data;
            auto received = viewer.receive_frame(header, data, 150ms);
            if (!received.ok()) {
                require(received.status() == Status::WaitTimeout && viewer.request_keyframe().ok(),
                        "request hardware IDR on static desktop");
                continue;
            }
            if (expected_stream && header.stream_id != *expected_stream) continue;
            std::vector<DecodedFrame> output;
            require(decoder.decode(data.data(), data.size(), header.pts_ms, header.keyframe, output).ok(),
                    "shared GPU access unit decodes without reference errors");
            require(output.empty(), "decoder delivers GPU textures without CPU fallback");
        }
        require(pictures >= target, "viewer decodes requested picture count");
    };
    decode(*a, *a_decoder, a_pictures, 8);
    decode(*b, *b_decoder, b_pictures, 8);
    require(captures == 1 && encoders == 1, "two real QUIC viewers share one GPU capture and encoder");
    uint16_t current_display = 0;
    for (size_t index = 0; index < a_info.displays.size(); ++index)
        if (a_info.displays[index].left == a_info.origin_x && a_info.displays[index].top == a_info.origin_y)
            current_display = static_cast<uint16_t>(index);
    auto selected = subscriptions(*a, {0, {}, {}, {current_display}});
    require(selected.streams.size() == 1, "GPU viewer enters subscription-set mode");
    decode(*a, *a_decoder, a_pictures, 4, selected.streams[0].stream_id);
    require(subscriptions(*a, {}).streams.empty(), "GPU viewer can temporarily unsubscribe all video");
    selected = subscriptions(*a, {0, {current_display}, {}, {}});
    require(selected.streams.size() == 1 && selected.streams[0].stream_id != 0,
            "GPU resubscription receives a fresh stream ID");
    require(a->request_display_keyframe(selected.streams[0].stream_id).ok(), "request targeted GPU stream IDR");
    decode(*a, *a_decoder, a_pictures, 4, selected.streams[0].stream_id);
    require(captures == 1 && encoders == 1, "GPU resubscription reuses source retained by the second connection");
    finish(a);
    require(b->request_keyframe().ok(), "remaining viewer requests hardware IDR");
    decode(*b, *b_decoder, b_pictures, 8);
    require(captures == 1 && encoders == 1, "remaining decoder continues without GPU resource replacement");
    finish(b);
}

void negotiated_shared_codec() {
    Fixture f;
    f.config.settings.codec = VideoCodec::Hevc;
    f.start();
    ServerInfo initial;
    auto a = f.connect(SessionMode::Desktop, kPermissionAll, {}, 0, &initial);
    require(initial.codec == VideoCodec::Hevc && keyframe(*a), "unrestricted viewer starts with configured HEVC");
    auto b = f.connect(SessionMode::Desktop, kPermissionAll & ~kPermissionInput, {}, 0, &initial, kVideoCodecH264);
    require(initial.codec == VideoCodec::H264 && keyframe(*b), "H264-only viewer receives a compatible Hello and IDR");
    ServerInfo changed;
    require(until([&] { return a->take_stream_update(changed) && changed.codec == VideoCodec::H264; }),
            "existing viewer learns common codec before incompatible payloads arrive");
    require(a->request_stream_options({StreamCodecPreference::Hevc, 0, StreamQuality::High}).ok(),
            "request codec incompatible with another viewer");
    StreamOptionsResult options;
    require(until([&] { return a->take_stream_options_result(options); }) &&
            options.code == StreamOptionsCode::Ok && options.codec == VideoCodec::H264,
            "unusable vote is retained while the result stays compatible with all viewers");
    require(a->request_keyframe().ok() && b->request_keyframe().ok() && keyframe(*a) && keyframe(*b),
            "refused codec does not break either stream");
    finish(b);
    require(until([&] { return a->take_stream_update(changed) && changed.codec == VideoCodec::Hevc; }) && keyframe(*a),
            "last restrictive receiver leaving restores preferred codec");
    require(f.media->capture_created == 1, "codec negotiation never recreates desktop capture");
    finish(a);

    Fixture restricted;
    restricted.config.settings.codec = VideoCodec::Hevc;
    restricted.start();
    auto first = restricted.connect(SessionMode::Desktop, kPermissionAll, {}, 0, &initial, kVideoCodecH264);
    auto later = restricted.connect();
    require(initial.codec == VideoCodec::H264 && keyframe(*first) && keyframe(*later),
            "reverse joining order also selects common decoding format");
    require(restricted.media->encoder_created == 1, "compatible later viewer reuses negotiated encoder");
    finish(first);
    require(until([&] { return later->take_stream_update(changed) && changed.codec == VideoCodec::Hevc; }),
            "first restrictive receiver leaving updates remaining connection");
    finish(later);
}
} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 1;
    if (argc >= 2 &&
        (std::string(argv[1]) ==
             "--portable-helper-manager-channel-server" ||
         std::string(argv[1]) ==
             "--portable-helper-manager-channel-slow-capture-server" ||
         std::string(argv[1]) ==
             "--portable-helper-manager-channel-fail-capture-server" ||
         std::string(argv[1]) ==
             "--portable-helper-manager-channel-fail-capture-retry-stop-server" ||
         std::string(argv[1]) ==
             "--portable-helper-manager-channel-wrong-capture-result-id-server" ||
         std::string(argv[1]) ==
             "--portable-helper-manager-channel-invalid-capture-result-status-server" ||
         std::string(argv[1]) ==
             "--portable-helper-manager-channel-invalid-capture-result-length-server" ||
         std::string(argv[1]) ==
             "--portable-helper-manager-channel-fail-stop-server" ||
         std::string(argv[1]) ==
             "--portable-helper-manager-channel-retry-stop-server" ||
         std::string(argv[1]) ==
             "--portable-helper-manager-channel-delayed-exit-server" ||
         std::string(argv[1]) ==
             "--portable-helper-manager-channel-slow-start-server"))
        return portable_helper_manager_channel_server_child(argc, argv);
    if (argc == 2 && std::string(argv[1]) ==
                         "--portable-helper-manager-exit-monitor-child") {
        Sleep(1500);
        return 23;
    }
    if (argc >= 2 &&
        (std::string(argv[1]) == "--portable-helper-control-server" ||
         std::string(argv[1]) ==
             "--portable-helper-negative-input-control-server" ||
         std::string(argv[1]) == "--portable-helper-worker-control-server" ||
         std::string(argv[1]) == "--portable-helper-worker-no-release-control-server" ||
         std::string(argv[1]) == "--portable-helper-worker-unvalidated-input-control-server" ||
         std::string(argv[1]) == "--portable-helper-worker-retry-cleanup-control-server"))
        return portable_helper_control_server_child(argc, argv);
    if (argc >= 2 &&
        std::string(argv[1]) == "--portable-helper-cleanup-journal-child")
        return portable_helper_cleanup_journal_child(argc, argv);
    if (argc >= 2 &&
        std::string(argv[1]) == "--portable-helper-cleanup-pipe-child")
        return portable_helper_cleanup_pipe_child(argc, argv);
    if (argc >= 2 && std::string(argv[1]) == "--elevated-handoff") return elevation_child(argc, argv);
    if (argc >= 2 && std::string(argv[1]) == "--portable-helper-pipe-client")
        return portable_helper_pipe_child(argc, argv);
    if (argc >= 2 &&
        std::string(argv[1]) == "--portable-helper-session-worker-client")
        return portable_helper_pipe_child(argc, argv);
    if (argc >= 2 &&
        std::string(argv[1]) == "--portable-helper-session-worker-auth-client")
        return portable_helper_pipe_child(argc, argv);
    if (argc >= 2 &&
        std::string(argv[1]) == "--portable-helper-session-worker-bad-ready-client")
        return portable_helper_pipe_child(argc, argv);
    if (argc >= 2 &&
        std::string(argv[1]) == "--portable-helper-session-worker-no-stop-ack-client")
        return portable_helper_pipe_child(argc, argv);
    if (argc >= 2 && std::string(argv[1]) == "--portable-helper-auth-client")
        return portable_helper_pipe_child(argc, argv);
    if (argc >= 2 && std::string(argv[1]) == "--portable-helper-supervisor-client")
        return portable_helper_pipe_child(argc, argv);
    const auto run = [](const char* name, auto test) {
        std::printf("\n%s\n", name);
        try { test(); }
        catch (const std::exception& error) { ++failures; std::printf("FAIL %s\n", error.what()); }
    };
    if (argc == 2 && std::string(argv[1]) == "--portable-helper-authorization") {
        run("portable helper crash-safe input journal",
            portable_helper_input_journal);
        run("portable helper exact desktop-scoped input cleanup plan",
            portable_helper_input_cleanup_plan);
        run("portable helper protected durable input journal store",
            portable_helper_input_journal_file_store);
        run("portable helper cleanup child crash recovery",
            portable_helper_cleanup_worker_crash_recovery);
        run("portable helper worker command-line validation",
            portable_helper_worker_command_line);
        run("portable helper authenticated cleanup-worker scope validation",
            portable_helper_input_cleanup_command_line_and_scope);
        run("portable helper generation-scoped authorization", portable_helper_authorization);
        run("portable helper receipt-to-worker approved session",
            portable_helper_approved_session);
        run("portable helper bounded worker revocation supervision",
            portable_helper_worker_supervision);
        run("portable helper authenticated SCM control-channel loop",
            portable_helper_service_channel_transport);
        run("portable helper authenticated elevated-manager channel",
            portable_helper_manager_channel_transport);
        run("portable helper parent elevated-manager lifecycle transaction",
            portable_helper_elevated_manager_parent_session);
        run("portable helper parent RPC rejection revokes forwarding gate",
            portable_helper_parent_rpc_rejection_revokes_gate);
        run("portable helper service session-worker control loop",
            portable_helper_service_session_worker_control_loop);
        run("portable helper retries input cleanup before stopping the service",
            portable_helper_service_retries_failed_input_cleanup);
        run("portable helper requires emergency input release",
            [] { portable_helper_service_requires_emergency_input_release(false); });
        run("portable helper keeps input grants disabled without physical-key conflict validation",
            [] { portable_helper_service_requires_emergency_input_release(true); });
        run("portable helper per-session worker pipe isolation",
            portable_helper_session_worker_pipe);
        run("portable helper session-worker launch and ready handshake",
            portable_helper_session_worker_handshake);
        run("portable helper releases input after worker exit without Stop acknowledgement",
            portable_helper_supervisor_releases_input_after_worker_exit_without_ack);
        run("portable helper winlogon token launch policy",
            portable_helper_winlogon_token_fail_closed);
        run("portable helper session-worker startup fail-closed paths",
            portable_helper_session_worker_rejects_forged_ready);
        run("portable helper authenticated grant and WorkerReady exchange",
            portable_helper_authorization_pipe);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 &&
        std::string(argv[1]) == "--portable-helper-manager-lifecycle") {
        run("portable helper manager process exit ownership monitor",
            portable_helper_manager_process_exit_monitor);
        run("portable helper cleanup retry after failure, exception and pipe loss",
            portable_helper_manager_cleanup_retries);
        run("portable helper elevated-manager lifecycle and in-flight cancellation",
            portable_helper_elevated_manager_parent_session);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--elevation") {
        run("portable helper protocol framing and replay protection", portable_helper_protocol);
        run("portable helper crash-safe input journal",
            portable_helper_input_journal);
        run("portable helper exact desktop-scoped input cleanup plan",
            portable_helper_input_cleanup_plan);
        run("portable helper protected durable input journal store",
            portable_helper_input_journal_file_store);
        run("portable helper cleanup child crash recovery",
            portable_helper_cleanup_worker_crash_recovery);
        run("portable helper authenticated cleanup pipe ACK-loss recovery",
            portable_helper_cleanup_worker_pipe_ack_loss);
        run("portable helper worker command-line validation",
            portable_helper_worker_command_line);
        run("portable helper authenticated cleanup-worker scope validation",
            portable_helper_input_cleanup_command_line_and_scope);
        run("portable helper generation-scoped authorization", portable_helper_authorization);
        run("portable helper receipt-to-worker approved session",
            portable_helper_approved_session);
        run("portable helper bounded worker revocation supervision",
            portable_helper_worker_supervision);
        run("portable helper authenticated SCM control-channel loop",
            portable_helper_service_channel_transport);
        run("portable helper authenticated elevated-manager channel",
            portable_helper_manager_channel_transport);
        run("portable helper parent elevated-manager lifecycle transaction",
            portable_helper_elevated_manager_parent_session);
        run("portable helper parent RPC rejection revokes forwarding gate",
            portable_helper_parent_rpc_rejection_revokes_gate);
        run("portable helper service session-worker control loop",
            portable_helper_service_session_worker_control_loop);
        run("portable helper retries input cleanup before stopping the service",
            portable_helper_service_retries_failed_input_cleanup);
        run("portable helper requires emergency input release",
            [] { portable_helper_service_requires_emergency_input_release(false); });
        run("portable helper keeps input grants disabled without physical-key conflict validation",
            [] { portable_helper_service_requires_emergency_input_release(true); });
        run("portable helper per-session worker pipe isolation",
            portable_helper_session_worker_pipe);
        run("portable helper session-worker launch and ready handshake",
            portable_helper_session_worker_handshake);
        run("portable helper releases input after worker exit without Stop acknowledgement",
            portable_helper_supervisor_releases_input_after_worker_exit_without_ack);
        run("portable helper winlogon token launch policy",
            portable_helper_winlogon_token_fail_closed);
        run("portable helper session-worker startup fail-closed paths",
            portable_helper_session_worker_rejects_forged_ready);
        run("portable helper authenticated grant and WorkerReady exchange",
            portable_helper_authorization_pipe);
        run("portable helper authenticated named-pipe transport", portable_helper_pipe_transport);
        run("elevation permission and cancellation", elevation_permissions);
        run("per-connection helper-ready lifecycle",
            helper_ready_state_tracks_the_viewer_lifetime);
        run("per-viewer portable helper capture stream",
            portable_helper_capture_uses_an_isolated_per_viewer_vp9_source);
        run("HostServer shutdown drains an in-flight helper capture",
            portable_helper_host_shutdown_drains_inflight_capture);
        run("per-viewer helper capture failure restores the shared stream",
            portable_helper_capture_failure_restores_the_shared_source);
        run("manager Capture RPC failure propagates through HostServer",
            portable_helper_manager_capture_failure_propagates_through_host_server);
        run("authenticated local elevation handoff", elevation_handoff);
        WSACleanup(); return failures ? 1 : 0;
    }
    if (argc == 2 && (std::string(argv[1]) == "--hardware" || std::string(argv[1]) == "--hardware-auto")) {
        run("hardware shared display", [&] { hardware_shared_display(std::string(argv[1]) == "--hardware-auto"); });
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--mode-ownership") {
        run("departed mode owner recovery", host_mode_departed_recovery);
        run("live mode ownership", host_mode_live_ownership);
        run("pending mode ownership", host_mode_pending_ownership);
        run("pending mode external edit", [] { host_mode_pending_external_change(false); });
        run("pending mode adapter replacement", [] { host_mode_pending_external_change(true); });
        run("shutdown transient mode recovery", [] { host_mode_shutdown_recovery(false); });
        run("shutdown persistent mode recovery", [] { host_mode_shutdown_recovery(true); });
        run("independent output mode ownership", host_mode_independent_ownership);
        run("unchanged mode releases reservation", [] { host_mode_no_write_ownership(true); });
        run("refused mode releases reservation", [] { host_mode_no_write_ownership(false); });
        WSACleanup(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--topology-recovery") {
        run("topology cleanup result ownership", display_topology_cleanup_observations);
        run("host topology outcomes across connections", host_topology_suite);
        WSACleanup(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--display-modes") {
        run("mode cleanup result ownership and in-flight observation", display_mode_cleanup_observations);
        for (const auto* kind : {"normal", "apply", "readback", "capture", "encoder"})
            run(kind, [&] { host_mode_failure(kind); });
        run("restore before switch", [] { host_mode_restore_before_selection(false); });
        run("restore before subscription", [] { host_mode_restore_before_selection(true); });
        run("mode retained and empty selection", host_mode_retained_and_empty);
        run("restore replaces switch target", [] { host_mode_restore_changes_target(false); });
        run("restore replaces subscription target", [] { host_mode_restore_changes_target(true); });
        run("rollback failure is retried", host_mode_rollback_retry);
        run("departed mode owner recovery", host_mode_departed_recovery);
        run("live mode ownership", host_mode_live_ownership);
        run("pending mode ownership", host_mode_pending_ownership);
        run("pending mode external edit", [] { host_mode_pending_external_change(false); });
        run("pending mode adapter replacement", [] { host_mode_pending_external_change(true); });
        run("shutdown transient mode recovery", [] { host_mode_shutdown_recovery(false); });
        run("shutdown persistent mode recovery", [] { host_mode_shutdown_recovery(true); });
        run("independent output mode ownership", host_mode_independent_ownership);
        run("unchanged mode releases reservation", [] { host_mode_no_write_ownership(true); });
        run("refused mode releases reservation", [] { host_mode_no_write_ownership(false); });
        WSACleanup(); return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--topology") {
        run("display controls reject stale topology", display_control_topology);
        run("display topology changes during capture initialization", display_topology_during_open);
        run("multiple display topology changes", multiple_display_topology);
        run("multiple display isolated recovery", multiple_display_recovery_isolation);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--display-streams") {
        run("multiple display streams in one connection", multiple_displays_one_connection);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--freshness") {
        run("sender queue age and observable recovery", sender_queue_freshness);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--cursors") {
        run("multiple display cursor snapshots", multiple_display_cursors);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--camera") {
        run("shared camera service and codec negotiation", shared_camera_service);
        run("camera 4:2:0 fallback on a full-color desktop", shared_camera_full_color);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--connections") {
        run("operator connection management", operator_connection_management);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--service-control") {
        run("authenticated service connection management", service_connection_management);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--power") {
        run("session power request ownership", session_power_requests);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--clipboard-direction") {
        run("clipboard directions and independent file permissions", clipboard_directions);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--revocation") {
        run("running services stop when their permission is revoked",
            running_services_revocation);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--keyframe-rate") {
        run("viewer keyframe request rate limiting", viewer_keyframe_requests_are_bounded);
        WSACleanup();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--backpressure") {
        run("video application backpressure and recovery", video_backpressure);
        run("sender queue age and observable recovery", sender_queue_freshness);
        WSACleanup();
        return failures ? 1 : 0;
    }
    // Only an argument-free invocation may select the full suite. A misspelled
    // or unsupported focused selector must not silently run unrelated tests.
    if (argc != 1) {
        std::fprintf(stderr, "host parity: unknown test selection or unexpected arguments; "
                             "run without arguments to select the full suite\n");
        WSACleanup();
        return 2;
    }
    run("elevation permission and cancellation", elevation_permissions);
    run("per-connection helper-ready lifecycle",
        helper_ready_state_tracks_the_viewer_lifetime);
    run("per-viewer portable helper capture stream",
        portable_helper_capture_uses_an_isolated_per_viewer_vp9_source);
    run("HostServer shutdown drains an in-flight helper capture",
        portable_helper_host_shutdown_drains_inflight_capture);
    run("per-viewer helper capture failure restores the shared stream",
        portable_helper_capture_failure_restores_the_shared_source);
    run("authenticated local elevation handoff", elevation_handoff);
    run("clipboard directions and independent file permissions", clipboard_directions);
    run("running services stop when their permission is revoked",
        running_services_revocation);
    run("session power request ownership", session_power_requests);
    run("static desktop, follower requests and audio", static_desktop_and_followers);
    run("global policy", [] { global_policy(false); });
    run("global policy with frozen UI permissions", [] { global_policy(true); });
    run("policy changed during approval", pending_approval);
    run("publisher-only audio", publisher_only_audio);
    run("audio enabled after admission", late_audio_source);
    run("desktop changed during admission", desktop_switch_during_admission);
    run("viewer keyframe request rate limiting", viewer_keyframe_requests_are_bounded);
    run("independent display subscriptions and resource lifetime", independent_displays);
    run("multiple display streams in one connection", multiple_displays_one_connection);
    run("multiple display rollback and one vote per connection", multiple_display_failures_and_votes);
    run("multiple display backpressure and fair recovery", multiple_displays_backpressure);
    run("multiple display independent cursors", multiple_display_cursors);
    run("multiple display topology changes", multiple_display_topology);
    run("mode cleanup result ownership and in-flight observation", display_mode_cleanup_observations);
    for (const auto* kind : {"normal", "apply", "readback", "capture", "encoder"})
        run(kind, [&] { host_mode_failure(kind); });
    run("restore before switch", [] { host_mode_restore_before_selection(false); });
    run("restore before subscription", [] { host_mode_restore_before_selection(true); });
    run("mode retained and empty selection", host_mode_retained_and_empty);
    run("restore replaces switch target", [] { host_mode_restore_changes_target(false); });
    run("restore replaces subscription target", [] { host_mode_restore_changes_target(true); });
    run("rollback failure is retried", host_mode_rollback_retry);
    run("departed mode owner recovery", host_mode_departed_recovery);
    run("live mode ownership", host_mode_live_ownership);
    run("pending mode ownership", host_mode_pending_ownership);
    run("pending mode external edit", [] { host_mode_pending_external_change(false); });
    run("pending mode adapter replacement", [] { host_mode_pending_external_change(true); });
    run("shutdown transient mode recovery", [] { host_mode_shutdown_recovery(false); });
    run("shutdown persistent mode recovery", [] { host_mode_shutdown_recovery(true); });
    run("independent output mode ownership", host_mode_independent_ownership);
    run("unchanged mode releases reservation", [] { host_mode_no_write_ownership(true); });
    run("refused mode releases reservation", [] { host_mode_no_write_ownership(false); });
    run("display controls reject stale topology", display_control_topology);
    run("topology cleanup result ownership", display_topology_cleanup_observations);
    run("host topology outcomes across connections", host_topology_suite);
    run("display topology changes during capture initialization", display_topology_during_open);
    run("multiple display isolated recovery", multiple_display_recovery_isolation);
    run("failed selection preserves subscriptions", refused_display_keeps_stream);
    run("concurrent admission and display renumbering", concurrent_display_admission);
    run("shared codec negotiation", negotiated_shared_codec);
    run("decoder capabilities follow display subscriptions", display_codec_intersection);
    run("multiuser quality across displays", multiuser_quality);
    run("global codec preference voting", global_codec_preferences);
    run("runtime hardware to software recovery", runtime_software_recovery);
    run("shared camera service and codec negotiation", shared_camera_service);
    run("camera 4:2:0 fallback on a full-color desktop", shared_camera_full_color);
    run("operator connection management", operator_connection_management);
    run("authenticated service connection management", service_connection_management);
    run("host application latency probes", application_latency);
    run("video application backpressure and recovery", video_backpressure);
    run("sender queue age and observable recovery", sender_queue_freshness);
    run("slow viewer independent display", slow_viewer_independent_display);
    WSACleanup();
    std::printf("host parity: %d failed scenario(s)\n", failures);
    return failures ? 1 : 0;
}
