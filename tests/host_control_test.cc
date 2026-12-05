// Checks for the host controls (protocol v38): console lock, remote restart and
// blocking the operator's local input. A loopback viewer asks for each action,
// the host relays it to a synthetic backend (no real restart or input block),
// and the check follows the result, the counters and the automatic release
// when the permission is revoked or the session ends, even with a stalled
// clipboard reader. Also checks clipboard baselines, revocation and echo
// suppression across delayed reads. Needs an interactive
// desktop because the stream lives inside a desktop session, so it skips
// itself when no desktop exists.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "chast/host_server.h"
#include "host_media_stub.h"
#include "chast/security.h"
#include "clipboard_stub.h"

namespace {

int failures = 0;

void check(bool condition, const char* what) {
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

void skip(const char* what) {
    std::printf("skip %s\n", what);
}

const std::string& password() {
    static const std::string value = "host-control-password";
    return value;
}

uint16_t free_udp_port() {
    const SOCKET socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket == INVALID_SOCKET) {
        return 0;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    uint16_t port = 0;
    if (bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
        sockaddr_in bound{};
        int length = sizeof(bound);
        if (getsockname(socket, reinterpret_cast<sockaddr*>(&bound), &length) == 0) {
            port = ntohs(bound.sin_port);
        }
    }
    closesocket(socket);
    return port;
}

bool wait_for(const std::function<bool()>& predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return predicate();
}

std::filesystem::path temp_dir() {
    wchar_t buffer[MAX_PATH]{};
    GetTempPathW(MAX_PATH, buffer);
    const std::filesystem::path dir =
        std::filesystem::path(buffer) / L"chast-host-control-test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

// Stands in for ExitWindowsEx, LockWorkStation and BlockInput: records every
// call and lets one case fail on demand.
struct ControlState {
    std::mutex mutex;
    std::vector<std::pair<chast::HostAction, bool>> calls;
    std::atomic<bool> fail_next{false};
    std::atomic<bool> fail_unblock{false};

    std::function<bool(chast::HostAction, bool, std::string*)> hook() {
        return [this](chast::HostAction action, bool block_input, std::string* error) {
            std::lock_guard<std::mutex> lock(mutex);
            calls.emplace_back(action, block_input);
            if (fail_next.exchange(false) ||
                (fail_unblock.load() && action == chast::HostAction::BlockInput && !block_input)) {
                *error = "synthetic platform failure";
                return false;
            }
            return true;
        };
    }

    size_t count(chast::HostAction action, bool block_input) {
        std::lock_guard<std::mutex> lock(mutex);
        size_t total = 0;
        for (const auto& call : calls) {
            if (call.first == action && call.second == block_input) {
                ++total;
            }
        }
        return total;
    }
};

// Every read takes a snapshot, then waits for the test to let it return.
// This reproduces delayed rendering without touching the Windows clipboard.
struct ClipboardState {
    std::mutex mutex;
    std::condition_variable cv;
    size_t started = 0;
    size_t released = 0;
    size_t writes = 0;
    bool closing = false;
    bool timed_out = false;
    std::string text = "session baseline";

    bool read(chast::ClipboardContent& content) {
        std::unique_lock<std::mutex> lock(mutex);
        const size_t ticket = ++started;
        const std::string snapshot = text;
        if (!cv.wait_for(lock, std::chrono::seconds(30),
                         [&] { return closing || released >= ticket; })) {
            timed_out = true;
        }
        content = {};
        content.formats.push_back({chast::ClipboardFormat::Text,
                                   {snapshot.begin(), snapshot.end()}});
        return true;
    }

    bool write(const chast::ClipboardContent& content) {
        std::lock_guard<std::mutex> lock(mutex);
        text = content.text();
        ++writes;
        return true;
    }

    void set(const std::string& value) {
        std::lock_guard<std::mutex> lock(mutex);
        text = value;
    }

    bool has_started(size_t ticket) {
        std::lock_guard<std::mutex> lock(mutex);
        return started >= ticket;
    }

    bool has_write() {
        std::lock_guard<std::mutex> lock(mutex);
        return writes != 0;
    }

    void release(size_t ticket) {
        std::lock_guard<std::mutex> lock(mutex);
        released = ticket;
        cv.notify_all();
    }

    void close() {
        std::lock_guard<std::mutex> lock(mutex);
        closing = true;
        cv.notify_all();
    }
};

std::unique_ptr<chast::HostServer> start_host(uint16_t port, const std::filesystem::path& dir,
                                              std::shared_ptr<ControlState> control,
                                              std::shared_ptr<ClipboardState> clipboard,
                                              std::string* error, uint32_t max_viewers = 1,
                                              chast::DryRunInputApiResultProvider input_result = {},
                                              chast::DryRunInputDesktopProvider input_desktop = {},
                                              std::function<void(chast::HostServerConfig&)> configure = {}) {
    chast::HostServerConfig config;
    config.dry_run_input = true;
    config.dry_run_input_api_result_provider = std::move(input_result);
    config.dry_run_input_desktop_provider = std::move(input_desktop);
    use_empty_clipboard(config);
    config.clipboard_read = [clipboard](chast::ClipboardContent& content) {
        return clipboard->read(content);
    };
    config.clipboard_write = [clipboard](const chast::ClipboardContent& content) {
        return clipboard->write(content);
    };
    config.settings.bind_address = "127.0.0.1";
    config.settings.port = port;
    config.settings.carrier = false;
    config.settings.tunnel = false;
    config.settings.max_viewers = max_viewers;
    config.settings.allow_input = true;
    config.settings.allow_audio = false;
    config.settings.allow_microphone = false;
    config.settings.allow_restart = true;
    config.settings.allow_block_input = true;
    config.settings.auth_mode = chast::HostAuthMode::Password;
    config.settings.password_hash = chast::hash_password(password());
    config.settings.audit_spool = (dir / L"control.audit.jsonl").string();
    config.settings.file_receive_directory = (dir / L"receive").string();
    config.first_client_timeout_ms = 0;
    config.serve_once = false;
    config.max_consecutive_failures = 3;
    config.log = [](const std::string& line) { std::printf("     host: %s\n", line.c_str()); };
    config.host_control = control->hook();
    if (configure) configure(config);
    std::unique_ptr<chast::HostServer> server =
        chast::HostServer::create(std::move(config), error);
    if (!server) {
        return nullptr;
    }
    server->start();
    if (!wait_for(
            [&server] { return server->status().state == chast::HostState::Listening; },
            std::chrono::seconds(5))) {
        *error = "the host did not start listening";
        server->stop();
        return nullptr;
    }
    return server;
}

std::unique_ptr<chast::QuicSession> connect_viewer(uint16_t port,
                                                   const std::string& fingerprint,
                                                   chast::ServerInfo* info,
                                                   std::string* error,
                                                   chast::SessionMode mode = chast::SessionMode::Desktop) {
    chast::QuicClientConfig config;
    config.host = "127.0.0.1";
    config.port = port;
    config.idle_timeout_ms = 8000;
    config.pinned_fingerprint = fingerprint;
    config.password = password();
    config.session_mode = mode;
    std::unique_ptr<chast::QuicSession> session =
        chast::QuicSession::create_client(config, error);
    if (!session) {
        return nullptr;
    }
    const chast::Error connected = session->connect(std::chrono::seconds(8));
    if (!connected.ok()) {
        *error = "connect: " + connected.to_string();
        return nullptr;
    }
    const chast::Error handshaken = session->handshake(*info, std::chrono::seconds(8));
    if (!handshaken.ok()) {
        *error = "handshake: " + handshaken.to_string();
        return nullptr;
    }
    return session;
}

bool take_result(chast::QuicSession& session, chast::HostAction action,
                 chast::HostControlResult& result, std::chrono::milliseconds timeout) {
    return wait_for(
        [&] {
            chast::HostControlResult next;
            while (session.take_host_action_result(next)) {
                if (next.action == action) {
                    result = next;
                    return true;
                }
            }
            return false;
        },
        timeout);
}

void failed_block_restoration(const std::filesystem::path& dir) {
    for (const bool persistent : {false, true}) {
        auto control = std::make_shared<ControlState>();
        auto clipboard = std::make_shared<ClipboardState>();
        clipboard->close();
        std::string error;
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, persistent ? 2 : 1);
        check(host != nullptr, "input cleanup failure host starts without real platform effects");
        if (!host) continue;
        chast::ServerInfo info;
        auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(viewer != nullptr, "input cleanup failure viewer is admitted");
        if (viewer) {
            chast::HostControlResult result;
            check(viewer->request_host_action(chast::HostAction::BlockInput, true).ok() &&
                      take_result(*viewer, chast::HostAction::BlockInput, result, std::chrono::seconds(5)) &&
                      result.code == chast::HostActionCode::Ok && result.block_input,
                  "synthetic input block is active before cleanup failure");
            const auto viewers = host->viewers();
            const uint64_t id = viewers.empty() ? 0 : viewers.back().id;
            check(id != 0, "cleanup obligation has a real connection ID");
            control->fail_unblock = persistent;
            control->fail_next = !persistent;
            check(host->set_permissions(id, chast::kPermissionAll & ~chast::kPermissionBlockInput),
                  "live input-block permission is revoked");
            check(take_result(*viewer, chast::HostAction::BlockInput, result, std::chrono::seconds(5)) &&
                      result.code == chast::HostActionCode::Failed && result.block_input &&
                      result.reason == "synthetic platform failure",
                  "failed restoration reports Failed and keeps the actual block state");
            check(wait_for([&] { return !viewer->peer_alive(); }, std::chrono::seconds(8)),
                  "failed restoration closes the viewer instead of declaring successful cleanup");
            check(wait_for([&] { return control->count(chast::HostAction::BlockInput, false) >= 2; },
                           std::chrono::seconds(5)),
                  "session teardown retries a failed release on its owning thread");
            if (persistent) {
                check(wait_for([&] {
                    const auto pending = host->resource_cleanup();
                    return pending.size() == 1 && pending[0].connection_id == id && pending[0].block_input_pending;
                }, std::chrono::seconds(5)),
                      "listener retains the failed input cleanup obligation after its worker departs");
            } else {
                check(wait_for([&] { return !host->status().stats.block_input_active &&
                    host->status().stats.block_input_release_failures == 1; }, std::chrono::seconds(5)),
                      "successful teardown retry clears the block and preserves the failure count");
                check(host->resource_cleanup().empty(), "successful retry clears its input cleanup obligation");
            }
            viewer->finish_client({}, std::chrono::seconds(1));
        }
        host->stop();
        if (persistent) check(!host->resource_cleanup().empty(),
                              "stopping the listener does not erase unresolved input cleanup evidence");
    }
}

void input_teardown_results(const std::filesystem::path& dir) {
    for (const bool persistent : {false, true}) {
        auto control = std::make_shared<ControlState>();
        auto clipboard = std::make_shared<ClipboardState>();
        clipboard->close();
        auto downs = std::make_shared<std::atomic<unsigned>>(0);
        auto releases = std::make_shared<std::atomic<unsigned>>(0);
        auto provider = [=](const chast::InputSideEffectIntent& intent) {
            for (const auto& input : intent.inputs) {
                if (input.type != INPUT_KEYBOARD) continue;
                if ((input.ki.dwFlags & KEYEVENTF_KEYUP) != 0) {
                    const auto attempt = ++*releases;
                    if (persistent || attempt == 1)
                        return chast::DryRunInputApiResult{0u, ERROR_ACCESS_DENIED};
                } else ++*downs;
            }
            return chast::DryRunInputApiResult{1u, ERROR_SUCCESS};
        };
        std::string error;
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, persistent ? 2 : 1, provider);
        check(host != nullptr, "input teardown result host starts with a dry-run API seam");
        if (!host) continue;
        chast::ServerInfo info;
        auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(viewer != nullptr, "input teardown result viewer is admitted");
        if (viewer) {
            chast::InputEvent key;
            key.kind = chast::InputKind::Key;
            key.key.hid_usage = 0x04;
            key.key.action = chast::KeyAction::Down;
            check(viewer->send_input(key).ok() && wait_for([&] { return downs->load() == 1; },
                    std::chrono::seconds(5)), "real QUIC input reaches the injector's dry-run boundary");
            const auto viewers = host->viewers();
            const uint64_t id = viewers.empty() ? 0 : viewers.back().id;
            check(host->disconnect_viewer(id), "local disconnect starts actual input teardown");
            check(wait_for([&] { return !viewer->peer_alive() &&
                host->status().stats.input_cleanup.thread_joined; }, std::chrono::seconds(10)),
                  "host final input statistics wait for its injection thread to join");
            const auto cleanup = host->status().stats.input_cleanup;
            check(host->status().stats.transport_cleanup.complete(),
                  "host session teardown records the actual QUIC connection and send-buffer retirement");
            const auto media = host->status().stats.media_cleanup;
            check(!media.empty() && std::all_of(media.begin(), media.end(),
                      [](const auto& result) { return result.complete(); }),
                  "host final statistics include real per-subscription media retirement");
            if (persistent) {
                check(!cleanup.complete() && cleanup.held_keys == 1 &&
                    cleanup.failed_release_attempts == 3 && releases->load() == 3,
                      "persistent key-up failure remains in final host statistics");
                const auto pending = host->resource_cleanup();
                check(pending.size() == 1 && pending[0].connection_id == id && pending[0].input_pending &&
                    pending[0].input.thread_joined && pending[0].input.held_keys == 1 &&
                    !pending[0].transport_pending && pending[0].transport.complete(),
                      "listener preserves the retired worker's unresolved held-key obligation");
                auto rejected = connect_viewer(port, host->status().fingerprint, &info, &error);
                check(!rejected && error.find("previous input cleanup is unresolved") != std::string::npos,
                      "new admission is specifically refused while prior input cleanup is unresolved");
            } else {
                check(cleanup.complete() && cleanup.failed_release_attempts == 1 && releases->load() == 2 &&
                    host->resource_cleanup().empty(), "transient key-up failure is retried and clears its cleanup obligation");
                auto replacement = connect_viewer(port, host->status().fingerprint, &info, &error);
                check(replacement != nullptr, "sequential host admits another viewer after joined cleanup");
                if (replacement) {
                    check(replacement->send_input(key).ok() && wait_for([&] { return downs->load() == 2; },
                        std::chrono::seconds(5)), "replacement viewer uses a fresh working input injector");
                    const auto replacement_viewers = host->viewers();
                    if (!replacement_viewers.empty()) host->disconnect_viewer(replacement_viewers.back().id);
                    replacement->finish_client({}, std::chrono::seconds(1));
                }
            }
            viewer->finish_client({}, std::chrono::seconds(1));
        }
        host->stop();
        if (persistent) check(!host->resource_cleanup().empty(), "host stop does not erase failed key-release evidence");
    }
}

// A UAC prompt or lock screen while the viewer holds a key: the key is left on
// the Default desktop, so the listener refuses new desktop viewers until it
// is released there. It must heal on its own once Default has input again,
// and a files-only viewer, which has no input surface, is not refused.
void input_desktop_switch_recovery(const std::filesystem::path& dir) {
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>();
    clipboard->close();
    struct Desktop {
        std::mutex mutex;
        std::string name = "Default";
        unsigned downs = 0;
        unsigned calls = 0;
        unsigned ups_on_default = 0;
        unsigned ups_elsewhere = 0;
        bool fail_recovery = true;
        void set(const std::string& value) { std::lock_guard lock(mutex); name = value; }
        std::string get() { std::lock_guard lock(mutex); return name; }
    };
    auto desktop = std::make_shared<Desktop>();
    auto provider = [desktop](const chast::InputSideEffectIntent& intent) {
        std::lock_guard lock(desktop->mutex);
        ++desktop->calls;
        for (const auto& input : intent.inputs) {
            if (input.type != INPUT_KEYBOARD) continue;
            if ((input.ki.dwFlags & KEYEVENTF_KEYUP) == 0) ++desktop->downs;
            else if (desktop->name == "Default") {
                ++desktop->ups_on_default;
                if (desktop->fail_recovery) return chast::DryRunInputApiResult{0u, ERROR_ACCESS_DENIED};
            }
            else ++desktop->ups_elsewhere;
        }
        return chast::DryRunInputApiResult{1u, ERROR_SUCCESS};
    };
    const auto counter = [&desktop](unsigned Desktop::*field) -> unsigned {
        std::lock_guard lock(desktop->mutex);
        return (*desktop).*field;
    };
    std::string error;
    const auto port = free_udp_port();
    auto host = start_host(port, dir, control, clipboard, &error, 1, provider,
                           [desktop] { return desktop->get(); });
    check(host != nullptr, "desktop-switch host starts with a dry-run input desktop");
    if (!host) return;
    chast::ServerInfo info;
    auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
    check(viewer != nullptr, "desktop-switch viewer is admitted");
    if (viewer) {
        chast::InputEvent key;
        key.kind = chast::InputKind::Key;
        key.key.hid_usage = 0x04;
        key.key.action = chast::KeyAction::Down;
        check(viewer->send_input(key).ok() &&
                  wait_for([&] { return counter(&Desktop::downs) == 1; }, std::chrono::seconds(5)),
              "the viewer holds a key on the Default desktop");
        desktop->set("Winlogon");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        chast::InputEvent move;
        move.kind = chast::InputKind::Mouse;
        move.mouse.action = chast::MouseAction::Move;
        move.mouse.x = 10;
        move.mouse.y = 10;
        const unsigned before = counter(&Desktop::calls);
        check(viewer->send_input(move).ok() &&
                  wait_for([&] { return counter(&Desktop::calls) > before; }, std::chrono::seconds(5)),
              "input follows the session onto the secure desktop");
        const auto viewers = host->viewers();
        const uint64_t id = viewers.empty() ? 0 : viewers.back().id;
        check(host->disconnect_viewer(id), "the viewer is disconnected while the prompt is up");
        check(wait_for([&] { return !viewer->peer_alive() &&
            host->status().stats.input_cleanup.thread_joined; }, std::chrono::seconds(10)),
              "the abandoned-state session's injector joins");
        const auto cleanup = host->status().stats.input_cleanup;
        check(!cleanup.complete() && cleanup.abandoned_desktop_states == 1 && cleanup.held_keys == 0 &&
                  counter(&Desktop::ups_elsewhere) == 0 && counter(&Desktop::ups_on_default) == 0,
              "the key held on Default stays unresolved and is not lifted on the prompt");
        const auto pending = host->resource_cleanup();
        check(pending.size() == 1 && pending[0].input_pending && pending[0].input.abandoned_desktop_states == 1,
              "the listener keeps the abandoned-desktop input obligation");
        auto refused = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(!refused && error.find("previous input cleanup is unresolved") != std::string::npos,
              "a desktop viewer is refused while the key waits on another desktop");
        chast::ServerInfo files_info;
        auto files = connect_viewer(port, host->status().fingerprint, &files_info, &error,
                                    chast::SessionMode::FileTransfer);
        check(files != nullptr && (files->permissions() & chast::kPermissionInput) == 0,
              "a files-only viewer without input is still admitted");
        if (files) {
            const auto file_viewers = host->viewers();
            if (!file_viewers.empty()) host->disconnect_viewer(file_viewers.back().id);
            files->finish_client({}, std::chrono::seconds(1));
        }
        desktop->set("Default");
        check(wait_for([&] { return counter(&Desktop::ups_on_default) >= 1; }, std::chrono::seconds(6)),
              "the first post-stop recovery attempts a key-up on Default");
        const auto failed = host->resource_cleanup();
        check(failed.size() == 1 && failed[0].input_pending &&
                  failed[0].input.abandoned_desktop_states == 1,
              "the host retains the retry closure after a transient recovery failure");
        { std::lock_guard lock(desktop->mutex); desktop->fail_recovery = false; }
        check(wait_for([&] { return host->resource_cleanup().empty(); }, std::chrono::seconds(6)),
              "the obligation heals by itself once Default has input again");
        check(counter(&Desktop::ups_on_default) >= 2 && counter(&Desktop::ups_elsewhere) == 0,
              "the abandoned key is retried and released only on the Default desktop");
        auto replacement = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(replacement != nullptr, "a desktop viewer is admitted after the recovery");
        if (replacement) {
            const auto replacement_viewers = host->viewers();
            if (!replacement_viewers.empty()) host->disconnect_viewer(replacement_viewers.back().id);
            replacement->finish_client({}, std::chrono::seconds(1));
        }
        viewer->finish_client({}, std::chrono::seconds(1));
    }
    host->stop();
}

struct AudioLifetime {
    std::atomic<unsigned> voice_active{0}, voice_started{0}, voice_destroyed{0};
    std::atomic<unsigned> player_active{0}, player_started{0}, player_destroyed{0};
};

class LifetimeVoice final : public chast::IMicrophoneCapture {
public:
    explicit LifetimeVoice(std::shared_ptr<AudioLifetime> state) : state_(std::move(state)) {}
    ~LifetimeVoice() override { stop(); ++state_->voice_destroyed; }
    void start() override { if (!running_) { running_ = true; ++state_->voice_active; ++state_->voice_started; } }
    void stop() override { if (running_) { running_ = false; --state_->voice_active; } }
    bool take_packet(chast::EncodedAudio&) override { return false; }
    bool failed() const override { return false; }
    std::string error() const override { return {}; }
    chast::AudioInfo info() const override { return host_test::Audio{}.info(); }
    chast::AudioCaptureStats stats() const override { return {}; }
private:
    std::shared_ptr<AudioLifetime> state_;
    bool running_ = false;
};

class LifetimePlayer final : public chast::IAudioPlayer {
public:
    explicit LifetimePlayer(std::shared_ptr<AudioLifetime> state) : state_(std::move(state)) {}
    ~LifetimePlayer() override { stop(); ++state_->player_destroyed; }
    chast::Error start() override {
        if (!running_) { running_ = true; ++state_->player_active; ++state_->player_started; }
        return chast::Error::success();
    }
    void stop() override { if (running_) { running_ = false; --state_->player_active; } }
    chast::Error push(const chast::DecodedAudio&) override { return chast::Error::success(); }
    void set_clock_offset(int64_t) override {}
    void set_lead_ms(uint32_t) override {}
    void set_mute(bool) override {}
    bool muted() const override { return false; }
    chast::AudioPlayerStats stats() const override { return {}; }
    std::string error() const override { return {}; }
private:
    std::shared_ptr<AudioLifetime> state_;
    bool running_ = false;
};

void audio_member_teardown(const std::filesystem::path& dir) {
    auto state = std::make_shared<AudioLifetime>();
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>();
    std::string error;
    const auto port = free_udp_port();
    auto host = start_host(port, dir, control, clipboard, &error, 1, {}, {}, [state](auto& config) {
        host_test::use_media(config);
        config.settings.allow_microphone = true;
        config.voice_capture = [state](const chast::MicrophoneCaptureConfig&, std::string*) {
            return std::make_unique<LifetimeVoice>(state);
        };
        config.microphone_player = [state](const chast::AudioPlayerConfig&, std::string*) {
            return std::make_unique<LifetimePlayer>(state);
        };
    });
    check(host != nullptr, "audio teardown starts a synthetic host with a sequential listener");
    if (!host) return;
    for (unsigned round = 1; round <= 2; ++round) {
        chast::ServerInfo info;
        auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(viewer != nullptr, "a sequential viewer starts its own audio pipelines");
        if (!viewer) break;
        check(!host->status().stats.transport_cleanup.complete() && !host->status().stats.media_cleanup_observed,
              "a new live session cannot inherit the prior peer's completed cleanup statistics");
        const auto audio = host_test::Audio{}.info();
        check(viewer->start_microphone(audio).ok(), "the peer opens a real microphone transport stream");
        chast::AudioHeader header;
        header.sample_rate = audio.sample_rate;
        header.channels = audio.channels;
        header.frame_samples = audio.frame_samples;
        const uint8_t silence[] = {0xf8, 0xff, 0xfe};
        check(viewer->send_microphone(header, silence, sizeof(silence)).ok() &&
                  wait_for([&] { return state->player_active == 1; }, std::chrono::seconds(5)),
              "the host creates the synthetic playback endpoint for this peer");
        check(viewer->request_voice_call().ok() &&
                  wait_for([&] { return state->voice_active == 1 && state->voice_started == round; }, std::chrono::seconds(5)),
              "this peer starts an independently owned synthetic voice capture");
        const auto id = host->status().connection_id;
        check(host->disconnect_viewer(id), "local disconnect initiates this peer's audio cleanup");
        check(wait_for([&] { return state->voice_active == 0 && state->player_active == 0 &&
                      state->voice_destroyed == round && state->player_destroyed == round; }, std::chrono::seconds(8)),
              "voice capture and microphone playback actually stop and release before another peer arrives");
        check(wait_for([&] { return host->status().stats.transport_cleanup.complete(); }, std::chrono::seconds(5)),
              "audio teardown reaches the final transport callback barrier");
        const auto results = host->status().stats.media_cleanup;
        for (const char* resource : {"microphone_playback", "voice_capture"}) {
            check(std::any_of(results.begin(), results.end(), [&](const auto& result) {
                      return result.resource == resource && result.complete(); }),
                  "completed audio ownership is included in the ended session's cleanup evidence");
        }
        viewer.reset();
    }
    host->stop();
}

struct RestoreState {
    std::atomic<unsigned> factories{0}, restores{0};
    std::atomic<bool> removed{false}, fail{true};
};
class TestWallpaper final : public chast::WallpaperRemoval {
public:
    explicit TestWallpaper(std::shared_ptr<RestoreState> state) : state_(std::move(state)) {
        ++state_->factories; state_->removed = true;
    }
    bool active() const override { return active_; }
    bool restore(std::string* error) override {
        if (!active_) return true;
        ++state_->restores;
        if (state_->fail) { if (error) *error = "synthetic restore failure"; return false; }
        active_ = false; state_->removed = false; return true;
    }
private:
    std::shared_ptr<RestoreState> state_;
    bool active_ = true;
};
class PendingCleanupTask final : public chast::IElevationTask {
public:
    std::atomic<bool> requested{false}, cancelled{false}, finished{false};
    chast::ElevationState poll() override {
        return {0, cancelled ? chast::ElevationCode::Cancelled : chast::ElevationCode::Pending, {}};
    }
    void commit() override {}
    void cancel() override { cancelled = true; }
    chast::ElevationCleanupStatus cleanup_status() const override {
        chast::ElevationCleanupStatus result;
        result.supported = true;
        result.cancellation_requested = cancelled;
        result.startup_finished = result.calls_drained = finished;
        result.no_external_effects = true;
        return result;
    }
};

void restoration_and_helper_ledger(const std::filesystem::path& dir) {
    auto state = std::make_shared<RestoreState>();
    auto task = std::make_shared<PendingCleanupTask>();
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>();
    // This case observes helper/wallpaper retirement. Let unrelated clipboard
    // reads return; the separate clipboard cases deliberately hold them open.
    clipboard->close();
    std::string error;
    const auto port = free_udp_port();
    auto host = start_host(port, dir, control, clipboard, &error, 2, {}, {}, [state, task](auto& config) {
        host_test::use_media(config);
        config.settings.remove_wallpaper = true;
        config.settings.wallpaper_state.clear();
        config.wallpaper_remover = [state](std::string*) { return std::make_unique<TestWallpaper>(state); };
        config.elevation_state = [] { return chast::ElevationState{0, chast::ElevationCode::Available, {}}; };
        config.request_elevation = [task](const chast::ElevationRequestContext&) { task->requested = true; return task; };
    });
    check(host != nullptr, "restore ledger starts with synthetic wallpaper and helper boundaries");
    if (!host) return;
    chast::ServerInfo info;
    auto first = connect_viewer(port, host->status().fingerprint, &info, &error);
    check(first != nullptr, "the first wallpaper lease viewer is admitted");
    if (!first) return;
    const auto first_id = host->status().connection_id;
    check(first->request_elevation(811).ok() && wait_for([&] { return task->requested.load(); }, std::chrono::seconds(5)),
          "the first viewer starts a synthetic pending helper launch");
    auto second = connect_viewer(port, host->status().fingerprint, &info, &error);
    check(second != nullptr, "a second viewer shares the wallpaper baseline");
    if (!second) return;
    const auto second_id = host->status().connection_id;
    check(state->factories == 1, "multi-viewer host creates only one wallpaper removal owner");
    check(host->disconnect_viewer(first_id) && wait_for([&] { return !first->peer_alive(); }, std::chrono::seconds(5)),
          "the first viewer ends while its helper launch cleanup remains pending");
    check(state->removed && state->restores == 0,
          "first viewer teardown preserves the remaining viewer's removed wallpaper");
    check(host->disconnect_viewer(second_id) && wait_for([&] {
        const auto pending = host->resource_cleanup();
        return std::any_of(pending.begin(), pending.end(), [&](const auto& item) { return item.connection_id == second_id && item.wallpaper_pending; });
    }, std::chrono::seconds(6)), "the last viewer retains a failed wallpaper restore in the listener ledger");
    const auto pending = host->resource_cleanup();
    check(std::any_of(pending.begin(), pending.end(), [&](const auto& item) { return item.connection_id == first_id && item.elevation_pending; }),
          "successful input and media teardown do not erase an unresolved old helper task");
    task->finished = true;
    check(wait_for([&] {
        const auto current = host->resource_cleanup();
        return std::none_of(current.begin(), current.end(), [&](const auto& item) { return item.connection_id == first_id; }) &&
            std::any_of(current.begin(), current.end(), [&](const auto& item) { return item.connection_id == second_id && item.wallpaper_pending; });
    }, std::chrono::seconds(5)), "helper completion cannot erase another connection's pending wallpaper restoration");
    state->fail = false;
    check(wait_for([&] { return !state->removed && host->resource_cleanup().empty(); }, std::chrono::seconds(6)),
          "the listener retries and clears wallpaper cleanup only after the backend confirms restoration");
    first.reset(); second.reset(); host->stop();
}

void file_receiver_cleanup_ledger(const std::filesystem::path& dir, bool late_cancel) {
    const auto root = dir / (late_cancel ? "file-receiver-late-cancel" : "file-receiver-cleanup");
    std::filesystem::create_directories(root);
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
    std::string error;
    const auto port = free_udp_port();
    auto host = start_host(port, root, control, clipboard, &error, 2, {}, {}, [](auto& config) {
        config.settings.allow_file_transfer = true;
    });
    check(host != nullptr, "file cleanup ledger starts an isolated host");
    if (!host) return;
    chast::ServerInfo info;
    auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error, chast::SessionMode::FileTransfer);
    check(viewer && wait_for([&] { return host->status().connection_id != 0; }, std::chrono::seconds(5)),
          "file cleanup owner is admitted");
    if (!viewer) return;
    const auto id = host->status().connection_id;
    chast::FileOffer offer;
    offer.transfer_id = 6101; offer.name = "ledger.bin"; offer.size = 3;
    check(chast::sha256(reinterpret_cast<const uint8_t*>("abc"), 3, offer.sha256) && viewer->offer_file(offer).ok(),
          "viewer offers an isolated file for cleanup tracking");
    chast::FileAnswer answer;
    check(wait_for([&] { return viewer->take_file_answer(answer); }, std::chrono::seconds(5)) && answer.code == chast::FileCode::Ok,
          "file cleanup receiver is created and accepts the offer");
    std::filesystem::path part, sidecar;
    for (const auto& entry : std::filesystem::directory_iterator(root / "receive" / ".chast-partial")) {
        if (entry.path().extension() == L".part") part = entry.path();
        if (entry.path().extension() == L".chast") sidecar = entry.path();
    }
    check(viewer->send_file_data(offer.transfer_id, reinterpret_cast<const uint8_t*>("ab"), 2).ok(),
          "viewer sends an incomplete file prefix");
    if (late_cancel) {
        check(wait_for([&] {
            std::error_code ec;
            return std::filesystem::file_size(part, ec) == 2 && !ec;
        }, std::chrono::seconds(5)), "the delayed-cancel test reaches a classified file stream and persisted prefix");
        viewer->cancel_file_upload(offer.transfer_id);
        chast::FileResult failed;
        check(wait_for([&] { return viewer->take_file_result(failed); }, std::chrono::seconds(5)) && failed.code == chast::FileCode::IoError,
              "the stream fails before the delayed explicit cancellation reaches the host");
    }
    HANDLE blocked = CreateFileW(sidecar.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    check(blocked != INVALID_HANDLE_VALUE, "a real open sidecar blocks receiver cleanup");
    if (blocked == INVALID_HANDLE_VALUE) return;
    check(viewer->send_file_cancel(offer.transfer_id, chast::FileCode::Cancelled, "cleanup test").ok(),
          "viewer requests explicit discard without racing the stream abort");
    chast::FileResult answer_result;
    check(wait_for([&] { return viewer->take_file_result(answer_result); }, std::chrono::seconds(5)) &&
              answer_result.code == chast::FileCode::Cancelled, "host acknowledges cancellation while retaining cleanup evidence");
    viewer->cancel_file_upload(offer.transfer_id);
    check(host->disconnect_viewer(id) && wait_for([&] { return host->viewers().empty(); }, std::chrono::seconds(6)),
          "the file receiver's viewer ends while physical cleanup is blocked");
    check(wait_for([&] {
        const auto rows = host->resource_cleanup();
        return std::any_of(rows.begin(), rows.end(), [&](const auto& item) {
            return item.connection_id == id && item.file_receive_pending && item.input.complete() && item.transport.complete();
        });
    }, std::chrono::seconds(6)), "the receiver failure remains after actual input and transport completion barriers");
    const auto retained = host->resource_cleanup();
    check(std::any_of(retained.begin(), retained.end(), [&](const auto& item) {
        return item.connection_id == id && item.file_receive_pending && item.input.complete() && item.transport.complete() &&
            std::any_of(item.file_receivers.begin(), item.file_receivers.end(), [&](const auto& result) {
                return result.transfer_id == offer.transfer_id && result.calls_drained && result.file_closed &&
                    result.hash_closed && !result.complete(); });
    }), "successful input and transport cleanup cannot erase the old receiver's failure");
    auto next = connect_viewer(port, host->status().fingerprint, &info, &error, chast::SessionMode::FileTransfer);
    check(next && wait_for([&] { return host->status().connection_id != 0 && host->status().connection_id != id; }, std::chrono::seconds(5)),
          "a new viewer gets a distinct connection while the old file cleanup remains pending");
    if (next) {
        const auto next_id = host->status().connection_id;
        host->disconnect_viewer(next_id);
        check(wait_for([&] { return host->viewers().empty(); }, std::chrono::seconds(6)),
              "the unrelated viewer finishes its own session");
        const auto pending = host->resource_cleanup();
        check(std::any_of(pending.begin(), pending.end(), [&](const auto& item) { return item.connection_id == id && item.file_receive_pending; }),
              "the new viewer's completed cleanup does not remove the old receiver's obligation");
    }
    CloseHandle(blocked);
    check(wait_for([&] {
        const auto pending = host->resource_cleanup();
        return std::none_of(pending.begin(), pending.end(), [&](const auto& item) { return item.connection_id == id; });
    }, std::chrono::seconds(6)) && !std::filesystem::exists(part) && !std::filesystem::exists(sidecar),
          "listener cleanup retry deletes the owned artifacts before clearing the old connection record");
    viewer.reset(); next.reset(); host->stop();
}

void file_source_cleanup_flow(const std::filesystem::path& dir) {
    using namespace chast;
    const auto root = dir / "file-source-cleanup";
    const auto receive = root / "receive";
    std::filesystem::create_directories(receive);
    const std::string content(16384, 's');
    const auto source = receive / "source.bin";
    { std::ofstream file(source, std::ios::binary); file << content; }
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
    std::string error;
    const auto port = free_udp_port();
    auto host = start_host(port, root, control, clipboard, &error, 1, {}, {}, [](auto& config) {
        config.settings.allow_file_transfer = true;
    });
    check(host != nullptr, "file source cleanup starts an isolated file host");
    if (!host) return;
    ServerInfo info;
    auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error, SessionMode::FileTransfer);
    check(viewer && wait_for([&] { return host->status().connection_id != 0; }, std::chrono::seconds(5)),
          "file source cleanup admits a file-only peer");
    if (!viewer) return;
    const auto id = host->status().connection_id;
    check(viewer->file_transfer_id_available(9001) && viewer->reserve_file_transfer_id(9001) &&
              !viewer->reserve_file_transfer_id(9001) && !viewer->file_transfer_id_available(9001),
          "pending source ID reservation is atomic and excludes a duplicate reservation");
    viewer->release_file_transfer_id(9001);
    check(viewer->file_transfer_id_available(9001), "retiring a pending source releases its ID reservation");
    FileOffer upload;
    upload.transfer_id = 1; upload.name = "other-direction.bin"; upload.size = 3;
    sha256(reinterpret_cast<const uint8_t*>("abc"), 3, upload.sha256);
    check(viewer->offer_file(upload).ok(), "the peer reserves transfer ID one for an incoming upload");
    FileAnswer upload_answer;
    check(wait_for([&] { return viewer->take_file_answer(upload_answer); }, std::chrono::seconds(5)) &&
              upload_answer.code == FileCode::Ok, "the independent incoming upload is accepted");
    auto request = [&](uint32_t request_id) -> uint32_t {
        FileDownloadResult result;
        if (!viewer->request_file_download(request_id, "source.bin").ok() ||
            !wait_for([&] { return viewer->take_file_download_result(result); }, std::chrono::seconds(5)) ||
            result.code != FileCode::Ok) return 0;
        return result.transfer_id;
    };
    const auto early_id = request(101);
    check(early_id != 0 && early_id != upload.transfer_id,
          "host download allocation avoids an active peer upload ID");
    if (!early_id) { host->stop(); return; }
    check(viewer->send_file_cancel(early_id, FileCode::Cancelled, "cancel before accepting an offer").ok() &&
              wait_for([&] { return host->status().stats.file_send_cancels == 1; }, std::chrono::seconds(5)),
          "early download cancellation reaches the queued, hashing or offered source task");
    const auto offered_id = request(102);
    FileOffer offered;
    check(offered_id && wait_for([&] {
        while (viewer->take_file_offer(offered)) if (offered.transfer_id == offered_id) return true;
        return false;
    }, std::chrono::seconds(5)), "a later independent source task reaches its real QUIC offer");
    check(offered_id && viewer->send_file_cancel(offered_id, FileCode::Cancelled, "cancel offered source").ok() &&
              wait_for([&] { return host->status().stats.file_send_cancels == 2; }, std::chrono::seconds(5)),
          "offered source cancellation is counted once and closes the local source obligation");
    const auto success_id = request(103);
    FileOffer successful;
    check(success_id && wait_for([&] {
        while (viewer->take_file_offer(successful)) if (successful.transfer_id == success_id) return true;
        return false;
    }, std::chrono::seconds(5)) && successful.sha256 == [&] {
        std::array<uint8_t, 32> value{};
        sha256(reinterpret_cast<const uint8_t*>(content.data()), content.size(), value); return value;
    }(), "a new source hashes independently after the prior cancellations");
    check(success_id && viewer->send_file_answer(success_id, FileCode::Ok).ok(),
          "the peer accepts a source for actual sending");
    std::string received;
    FileUploadState state;
    check(wait_for([&] {
        FileChunk chunk;
        while (viewer->receive_file_chunk(chunk, std::chrono::milliseconds(0)).ok()) {
            if (chunk.transfer_id == success_id) received.append(reinterpret_cast<const char*>(chunk.data.data()), chunk.data.size());
        }
        return viewer->file_upload_state(success_id, state) && state.finished;
    }, std::chrono::seconds(5)) && state.error.empty() && received == content,
          "real QUIC sending drains all source bytes and the FIN");
    check(wait_for([&] {
        const auto rows = host->resource_cleanup();
        return std::any_of(rows.begin(), rows.end(), [&](const auto& row) {
            return row.connection_id == id && row.file_receive_pending && !row.file_source_pending &&
                std::any_of(row.file_sources.begin(), row.file_sources.end(), [&](const auto& value) {
                    return value.transfer_id == success_id && value.complete();
                });
        });
    }, std::chrono::seconds(5)), "source completion cannot erase the independent unfinished receiver obligation");
    check(viewer->send_file_result(success_id, FileCode::Ok, received.size()).ok() &&
              wait_for([&] { return host->status().stats.files_sent == 1; }, std::chrono::seconds(5)),
          "the host records successful sending after the peer confirms its result");
    check(viewer->send_file_data(upload.transfer_id, reinterpret_cast<const uint8_t*>("abc"), 3).ok() &&
              viewer->finish_file_upload(upload.transfer_id).ok(),
          "cancelling outgoing sources leaves the independent peer upload usable");
    FileResult upload_result;
    check(wait_for([&] { return viewer->take_file_result(upload_result); }, std::chrono::seconds(5)) &&
              upload_result.transfer_id == upload.transfer_id && upload_result.code == FileCode::Ok,
          "the unaffected upload publishes successfully after download cancellation");
    check(host->disconnect_viewer(id) && wait_for([&] { return host->viewers().empty(); }, std::chrono::seconds(6)),
          "the file source owner ends its actual session");
    check(wait_for([&] {
        const auto stats = host->status().stats;
        return stats.file_source_cleanup_observed && stats.file_source_cleanup.size() == 3 &&
            std::all_of(stats.file_source_cleanup.begin(), stats.file_source_cleanup.end(), [](const auto& item) { return item.complete(); });
    }, std::chrono::seconds(5)), "final per-connection statistics retain completed source IO, worker joins and access release");
    std::ifstream file(source, std::ios::binary);
    check(std::string(std::istreambuf_iterator<char>(file), {}) == content,
          "sender cleanup preserves the original source file");
    viewer.reset(); host->stop();
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::printf("FAIL WSAStartup\n");
        return 1;
    }
    const std::filesystem::path dir = temp_dir();
    const uint16_t port = free_udp_port();
    check(port != 0, "a loopback port is available");
    std::string error;
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>();
    std::unique_ptr<chast::HostServer> host =
        port == 0 ? nullptr : start_host(port, dir, control, clipboard, &error);
    check(host != nullptr, "the host-control host starts");
    if (host) {
        const std::string fingerprint = host->status().fingerprint;
        chast::ServerInfo info;
        std::unique_ptr<chast::QuicSession> viewer =
            connect_viewer(port, fingerprint, &info, &error);
        if (!viewer) {
            std::printf("     viewer: %s\n", error.c_str());
        }
        check(viewer != nullptr, "the desktop viewer is admitted");
        if (viewer) {
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            if (host->status().state != chast::HostState::Streaming) {
                skip("the host-control check needs a desktop stream");
            } else {
                check(wait_for([&] { return clipboard->has_started(1); },
                               std::chrono::seconds(5)),
                      "the clipboard baseline stays blocked during host controls");
                const chast::PermissionMask permissions = viewer->permissions();
                check((permissions & chast::kPermissionRestart) != 0,
                      "the host offers the restart permission");
                check((permissions & chast::kPermissionBlockInput) != 0,
                      "the host offers the block-input permission");

                chast::HostControlResult result;
                check(viewer->request_host_action(chast::HostAction::LockScreen).ok(),
                      "the viewer locks the console");
                check(take_result(*viewer, chast::HostAction::LockScreen, result,
                                  std::chrono::seconds(5)) &&
                          result.code == chast::HostActionCode::Ok && !result.block_input,
                      "the console lock is acknowledged");
                check(control->count(chast::HostAction::LockScreen, false) == 1,
                      "the lock reached the platform backend");

                check(viewer->request_host_action(chast::HostAction::Restart).ok(),
                      "the viewer restarts the host");
                check(take_result(*viewer, chast::HostAction::Restart, result,
                                  std::chrono::seconds(5)) &&
                          result.code == chast::HostActionCode::Ok,
                      "the restart is acknowledged");
                check(control->count(chast::HostAction::Restart, false) == 1,
                      "the restart reached the platform backend");

                control->fail_next.store(true);
                check(viewer->request_host_action(chast::HostAction::LockScreen).ok(),
                      "the viewer asks for a lock the backend refuses");
                check(take_result(*viewer, chast::HostAction::LockScreen, result,
                                  std::chrono::seconds(5)) &&
                          result.code == chast::HostActionCode::Failed &&
                          result.reason == "synthetic platform failure",
                      "a platform failure is reported with its reason");
                check(wait_for(
                          [&host] { return host->status().stats.host_action_failures == 1; },
                          std::chrono::seconds(5)),
                      "the host counts the failed action");

                check(viewer->request_host_action(chast::HostAction::BlockInput, true)
                          .ok(),
                      "the viewer blocks local input");
                check(take_result(*viewer, chast::HostAction::BlockInput, result,
                                  std::chrono::seconds(5)) &&
                          result.code == chast::HostActionCode::Ok && result.block_input,
                      "the block is acknowledged with its state");
                check(wait_for([&host] { return host->status().stats.block_input_active; },
                               std::chrono::seconds(5)),
                      "the host reports local input as blocked");
                check(control->count(chast::HostAction::BlockInput, true) == 1,
                      "the block reached the platform backend");

                check(viewer->request_host_action(chast::HostAction::BlockInput, true)
                          .ok(),
                      "the viewer repeats the same block");
                check(take_result(*viewer, chast::HostAction::BlockInput, result,
                                  std::chrono::seconds(5)) &&
                          result.code == chast::HostActionCode::Ok && result.block_input,
                      "repeating a block is idempotent");
                check(control->count(chast::HostAction::BlockInput, true) == 1,
                      "the backend is not called twice for the same state");

                check(viewer->request_host_action(chast::HostAction::BlockInput, false)
                          .ok(),
                      "the viewer unblocks local input");
                check(take_result(*viewer, chast::HostAction::BlockInput, result,
                                  std::chrono::seconds(5)) &&
                          result.code == chast::HostActionCode::Ok && !result.block_input,
                      "the unblock is acknowledged");
                check(wait_for([&host] { return !host->status().stats.block_input_active; },
                               std::chrono::seconds(5)),
                      "the host reports local input as released");

                check(viewer->request_host_action(chast::HostAction::BlockInput, true)
                          .ok(),
                      "the viewer blocks local input again");
                check(take_result(*viewer, chast::HostAction::BlockInput, result,
                                  std::chrono::seconds(5)) &&
                          result.code == chast::HostActionCode::Ok && result.block_input,
                      "the second block is acknowledged");
                host->set_permissions(chast::kPermissionAll & ~chast::kPermissionBlockInput);
                check(take_result(*viewer, chast::HostAction::BlockInput, result,
                                  std::chrono::seconds(5)) &&
                          result.code == chast::HostActionCode::Denied &&
                          !result.block_input &&
                          result.reason == "the host released local input",
                      "revoking the permission releases local input and tells the viewer");
                check(wait_for([&host] { return !host->status().stats.block_input_active; },
                               std::chrono::seconds(5)),
                      "the host clears the block after the revocation");
                check(control->count(chast::HostAction::BlockInput, false) == 2,
                      "the revocation released the backend block");
                check(wait_for(
                          [&viewer] {
                              return (viewer->permissions() & chast::kPermissionBlockInput) == 0;
                          },
                          std::chrono::seconds(5)),
                      "the viewer learns that block input was revoked");
                const chast::Error refused =
                    viewer->request_host_action(chast::HostAction::BlockInput, true);
                check(!refused.ok() && refused.status() == chast::Status::PermissionDenied,
                      "the viewer refuses to queue a revoked block");
                check(wait_for(
                          [&host] { return host->status().stats.host_actions == 7; },
                          std::chrono::seconds(5)),
                      "no host action was sent for the revoked block");

                host->set_permissions(chast::kPermissionAll);
                check(wait_for(
                          [&viewer] {
                              return (viewer->permissions() & chast::kPermissionBlockInput) != 0;
                          },
                          std::chrono::seconds(5)),
                      "the viewer sees the restored block-input permission");
                check(viewer->request_host_action(chast::HostAction::BlockInput, true)
                          .ok(),
                      "the viewer blocks local input once more");
                check(take_result(*viewer, chast::HostAction::BlockInput, result,
                                  std::chrono::seconds(5)) &&
                          result.code == chast::HostActionCode::Ok && result.block_input,
                      "the restored block is acknowledged");
                check(wait_for([&host] { return host->status().stats.block_input_active; },
                               std::chrono::seconds(5)),
                      "the host reports the restored block");

                check(viewer->request_screenshot(0).ok(),
                      "the viewer asks for a host screenshot");
                chast::ScreenshotResult shot;
                check(wait_for([&] { return viewer->take_screenshot(shot); },
                               std::chrono::seconds(10)) &&
                          shot.code == chast::ScreenshotCode::Ok && shot.width != 0 &&
                          shot.height != 0 && shot.png.size() > 8 &&
                          std::memcmp(shot.png.data(), "\x89PNG\r\n\x1a\n", 8) == 0,
                      "the host answers with a PNG of its pre-encode frame");

                auto await_read = [&](size_t ticket) {
                    return wait_for([&] { return clipboard->has_started(ticket); },
                                    std::chrono::seconds(5));
                };
                clipboard->release(1);
                check(await_read(2), "clipboard polling resumes after the slow baseline");
                chast::ClipboardContent received;
                check(wait_for([&] { return viewer->take_clipboard_content(received); },
                               std::chrono::seconds(5)) &&
                          received.text() == "session baseline",
                      "the delayed opening baseline is sent once to the viewer");

                clipboard->set("first local copy");
                clipboard->release(2);
                check(await_read(3), "the next clipboard read observes the local copy");
                clipboard->release(3);
                check(wait_for([&] { return viewer->take_clipboard_content(received); },
                               std::chrono::seconds(5)) && received.text() == "first local copy",
                      "a local clipboard change is sent after the baseline");
                check(viewer->clipboard_contents_received() == 2,
                      "the baseline is not repeated with the first change");

                check(await_read(4), "a clipboard poll is blocked before revocation");
                host->set_permissions(chast::kPermissionAll & ~chast::kPermissionClipboard);
                check(wait_for([&] {
                          return (viewer->permissions() & chast::kPermissionClipboard) == 0;
                      }, std::chrono::seconds(5)),
                      "clipboard revocation responds while a read is blocked");
                check(wait_for([&] {
                    const auto pending = host->resource_cleanup();
                    return pending.size() == 1 && pending[0].clipboard_pending;
                }, std::chrono::seconds(5)),
                      "live clipboard revocation retains a pending backend cleanup obligation");
                clipboard->set("copy while permission was off");
                clipboard->release(4);
                host->set_permissions(chast::kPermissionAll);
                check(wait_for([&] {
                          return (viewer->permissions() & chast::kPermissionClipboard) != 0;
                      }, std::chrono::seconds(5)), "clipboard permission is restored");
                check(await_read(5), "restoration starts a fresh clipboard baseline");
                clipboard->release(5);
                check(await_read(6), "polling follows the restored baseline");
                check(wait_for([&] { return viewer->take_clipboard_content(received); },
                               std::chrono::seconds(5)) &&
                          received.text() == "copy while permission was off",
                      "restoration sends the current item, not the revoked read");
                check(viewer->clipboard_contents_received() == 3,
                      "neither the stale read nor copies made while revoked are replayed");

                chast::ClipboardContent remote;
                const std::string remote_text = "viewer copy";
                remote.formats.push_back({chast::ClipboardFormat::Text,
                                          {remote_text.begin(), remote_text.end()}});
                check(viewer->send_clipboard_content(std::move(remote)).ok(),
                      "a viewer write is queued while a local read is blocked");
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                check(!clipboard->has_write(), "clipboard writes do not race a blocked read");
                clipboard->release(6);
                check(wait_for([&] { return clipboard->has_write(); }, std::chrono::seconds(5)),
                      "the queued write completes after the read is released");
                check(await_read(7), "a stale read is replaced after the viewer write");
                clipboard->release(7);
                check(await_read(8), "polling resumes after the viewer write");
                check(viewer->clipboard_contents_received() == 3,
                      "the old snapshot and viewer write are not echoed back");

                clipboard->set("copy after restoration");
                clipboard->release(8);
                check(await_read(9), "local copies continue after restoration");
                clipboard->release(9);
                check(wait_for([&] { return viewer->take_clipboard_content(received); },
                               std::chrono::seconds(5)) &&
                          received.text() == "copy after restoration",
                      "a new local copy is delivered after restoration");
                check(await_read(10), "a clipboard read remains blocked at disconnect");
            }
            chast::ClientStats stats;
            viewer->finish_client(stats, std::chrono::seconds(5));
            viewer.reset();
            if (host->status().state == chast::HostState::Streaming ||
                host->status().stats.block_input_active) {
                check(wait_for([&host] { return !host->status().stats.block_input_active; },
                               std::chrono::seconds(15)),
                      "ending the session releases local input");
            } else {
                check(true, "ending the session releases local input");
            }
            check(control->count(chast::HostAction::BlockInput, false) >= 3,
                  "the session end unblocked the platform backend");
            if (clipboard->has_started(10)) {
                check(wait_for([&] {
                    const auto pending = host->resource_cleanup();
                    return !pending.empty() && pending[0].clipboard_pending;
                }, std::chrono::seconds(5)),
                      "departed session retains its blocked clipboard cleanup obligation");
                const auto old_cleanup = host->resource_cleanup();
                const uint64_t old_cleanup_id = old_cleanup.empty() ? 0 : old_cleanup[0].connection_id;
                viewer = connect_viewer(port, fingerprint, &info, &error);
                check(viewer != nullptr,
                      "a new viewer connects while the old clipboard read is blocked");
                if (viewer) {
                    chast::HostControlResult result;
                    check(viewer->request_host_action(chast::HostAction::LockScreen).ok() &&
                              take_result(*viewer, chast::HostAction::LockScreen, result,
                                          std::chrono::seconds(5)) &&
                              result.code == chast::HostActionCode::Ok,
                          "the new viewer's controls do not wait for the old read");
                    bool owner_preserved = true;
                    const auto ownership_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(750);
                    do {
                        const auto pending = host->resource_cleanup();
                        owner_preserved = pending.size() == 1 && pending[0].connection_id == old_cleanup_id &&
                                          pending[0].clipboard_pending;
                        if (!owner_preserved) break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    } while (std::chrono::steady_clock::now() < ownership_deadline);
                    check(owner_preserved,
                          "replacement viewer cannot inherit the old connection's pending clipboard call");
                    clipboard->release(10);
                    check(wait_for([&] { return host->resource_cleanup().empty(); }, std::chrono::seconds(5)),
                          "old clipboard cleanup completes while the replacement viewer remains connected");
                    check(wait_for([&] { return clipboard->has_started(11); },
                                   std::chrono::seconds(5)),
                          "the new session takes its own clipboard baseline");
                    clipboard->release(11);
                    check(wait_for([&] { return clipboard->has_started(12); },
                                   std::chrono::seconds(5)),
                          "the new session starts polling after its baseline");
                    chast::ClipboardContent fresh;
                    check(wait_for([&] { return viewer->take_clipboard_content(fresh); },
                                   std::chrono::seconds(5)) &&
                              fresh.text() == "copy after restoration" &&
                              viewer->clipboard_contents_received() == 1,
                          "the new session sends only its own baseline, not the old result");
                    viewer->finish_client({}, std::chrono::seconds(5));
                    viewer.reset();
                }
            }
        }
        clipboard->close();
        host->stop();
        check(!clipboard->timed_out, "all slow clipboard reads were released by the test");
        host.reset();
    }
    failed_block_restoration(dir);
    input_teardown_results(dir);
    input_desktop_switch_recovery(dir);
    audio_member_teardown(dir);
    restoration_and_helper_ledger(dir);
    file_receiver_cleanup_ledger(dir, false);
    file_receiver_cleanup_ledger(dir, true);
    file_source_cleanup_flow(dir);
    WSACleanup();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    if (failures != 0) {
        std::printf("host-control checks FAILED (%d)\n", failures);
        return 1;
    }
    std::printf("host-control checks passed\n");
    return 0;
}
