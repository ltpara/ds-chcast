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
#include <ole2.h>
#include <shlobj.h>

#include <algorithm>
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
#include "chast/machine_state_security.h"
#include "clipboard_stub.h"
#include "../src/win/file_access_query.h"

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

bool initialize_private_clipboard_station(std::string* error, bool* unavailable) {
    if (error) error->clear();
    if (unavailable) *unavailable = false;
    const std::wstring name = L"ChastHostOle-" + std::to_wstring(GetCurrentProcessId());
    const HWINSTA station = CreateWindowStationW(name.c_str(), 0, WINSTA_ALL_ACCESS, nullptr);
    if (!station) {
        const DWORD code = GetLastError();
        if (unavailable) *unavailable = code == ERROR_ACCESS_DENIED;
        if (error) *error = "cannot create private OLE window station: " + std::to_string(code);
        return false;
    }
    if (!SetProcessWindowStation(station)) {
        const DWORD code = GetLastError();
        if (unavailable) *unavailable = code == ERROR_ACCESS_DENIED;
        if (error) *error = "cannot select private OLE window station: " + std::to_string(code);
        return false;
    }
    const HDESK desktop = CreateDesktopW(L"Default", nullptr, nullptr, 0,
        DESKTOP_CREATEWINDOW | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS, nullptr);
    if (!desktop || !SetThreadDesktop(desktop)) {
        const DWORD code = GetLastError();
        if (unavailable) *unavailable = code == ERROR_ACCESS_DENIED;
        if (error) *error = "cannot select private OLE desktop: " + std::to_string(code);
        return false;
    }
    const HRESULT result = OleInitialize(nullptr);
    if (FAILED(result)) {
        if (error) *error = "cannot initialize the private OLE apartment: " + std::to_string(static_cast<unsigned long>(result));
        return false;
    }
    return true;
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
    std::vector<std::thread::id> block_threads;

    std::function<bool(chast::HostAction, bool, std::string*)> hook() {
        return [this](chast::HostAction action, bool block_input, std::string* error) {
            std::lock_guard<std::mutex> lock(mutex);
            calls.emplace_back(action, block_input);
            if (action == chast::HostAction::BlockInput) block_threads.push_back(std::this_thread::get_id());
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
    bool same_block_thread() {
        std::lock_guard lock(mutex);
        return !block_threads.empty() && std::all_of(block_threads.begin(), block_threads.end(),
            [&](const auto& id) { return id == block_threads.front(); });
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

void durable_admission_flow(const std::filesystem::path& dir) {
    for (const unsigned max_viewers : {1u, 2u}) {
        const auto root = dir / ("durable-" + chast::random_token(16));
        std::string error;
        check(chast::harden_machine_state_directory(root.wstring(), &error), "durable host test root is isolated and protected");
        auto released = std::make_shared<std::atomic<bool>>(false);
        auto calls = std::make_shared<std::atomic<unsigned>>(0);
        auto prepared_calls = std::make_shared<std::atomic<unsigned>>(0);
        auto power_calls = std::make_shared<std::atomic<unsigned>>(0), power_prepared = std::make_shared<std::atomic<unsigned>>(0);
        std::shared_ptr<chast::ControlCleanupJournal> journal;
        std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
        auto control = std::make_shared<ControlState>(); auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, max_viewers, {}, {}, [&](auto& config) {
            host_test::use_media(config);
            config.settings.tunnel_id = "durable-host-fixture";
            config.settings.keep_awake = true;
            config.settings.remove_wallpaper = false;
            config.observed_power_request_factory = [&, released, power_calls, power_prepared](bool display, std::string* error, chast::PowerRequestObserver observer) {
                return chast::create_observed_session_power_request(display, error, std::move(observer), [&, released, power_calls, power_prepared](const auto& intent) {
                    ++*power_calls;
                    std::vector<uint8_t> bytes; std::string local;
                    const auto states = journal->sessions();
                    if (chast::encode_control_cleanup_power_intent(intent, bytes, &local) && states.size() == 1 &&
                        std::any_of(states[0].resources.begin(), states[0].resources.end(), [&](const auto& r) {
                            return r.kind == chast::ControlCleanupResourceKind::Power && r.id >= 64 && r.effect_pending &&
                                r.effect_sequence == intent.sequence && r.effect_intent == bytes;
                        })) ++*power_prepared;
                    if (intent.api == chast::PowerRequestApi::Create) return chast::PowerRequestApiReturn{0xabcd, ERROR_SUCCESS};
                    if (intent.api == chast::PowerRequestApi::Clear && !released->load()) return chast::PowerRequestApiReturn{0, ERROR_ACCESS_DENIED};
                    return chast::PowerRequestApiReturn{1, ERROR_SUCCESS};
                });
            };
            config.cleanup_coordinator_factory = [&](const chast::ControlCleanupStoreIdentity& identity, std::string* failure) {
                journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure);
                if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal);
                return coordinator;
            };
            config.dry_run_input_observer = [&, calls, prepared_calls](const INPUT&) {
                ++*calls;
                const auto sessions = journal->sessions();
                if (sessions.size() == 1 && std::any_of(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& resource) {
                    return resource.kind == chast::ControlCleanupResourceKind::Input && resource.effect_pending;
                })) ++*prepared_calls;
            };
        });
        check(host && journal && coordinator, "actual HostServer opens the supplied trusted producer before its first admission");
        if (!host || !journal) { std::printf("     durable host: %s\n", error.c_str()); continue; }
        chast::ServerInfo info; auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(viewer != nullptr, "desktop durable admission traverses the actual QUIC handshake in both listener modes");
        if (viewer) {
            check(wait_for([&] { const auto states = journal->sessions(); return states.size() == 1 && states[0].resources.size() == 14; },
                std::chrono::seconds(5)), "actual power object has an independent durable preparation before its APIs");
            const auto contexts = journal->sessions(); const auto viewers = host->viewers();
            check(contexts.size() == 1 && contexts[0].resources.size() == 14 && !viewers.empty() &&
                contexts[0].context.runtime_id == host->runtime_id() && contexts[0].context.connection_id == viewers[0].id &&
                contexts[0].context.session_id == viewers[0].session_id,
                "durable context uses the actual host runtime and preallocated native connection/session IDs");
            chast::InputEvent key; key.kind = chast::InputKind::Key; key.key = {chast::KeyAction::Down, 0x04};
            check(viewer->send_input(key).ok() && wait_for([&] { return calls->load() != 0; }, std::chrono::seconds(5)) &&
                calls->load() == prepared_calls->load(), "actual injection callback executes only after its exact input intent is on disk");
            viewer->finish_client({}, std::chrono::seconds(1)); viewer.reset();
            check(wait_for([&] { return host->viewers().empty(); }, std::chrono::seconds(5)), "durable viewer leaves its native worker");
            check(!journal->sessions()[0].verified(), "failed original power cleanup keeps the durable session pending");
        }
        host->stop(); host.reset();
        // No HostServer/resource_cleanup/UI access from this point onward.
        released->store(true);
        check(wait_for([&] { return coordinator->retained() == 0; }, std::chrono::seconds(6)) &&
            !journal->sessions().empty() && journal->sessions()[0].verified(),
            "background original-owner proof is durable after the viewer and listener are destroyed");
        check(power_calls->load() == power_prepared->load(), "every actual host power API callback has its exact object intent on disk first");
        coordinator.reset(); journal.reset();
    }
}
void durable_clipboard_tree_flow(const std::filesystem::path& dir) {
    const auto root = dir / ("durable-clipboard-tree-" + chast::random_token(16));
    std::string error;
    check(chast::harden_machine_state_directory(root.wstring(), &error),
        "durable clipboard tree test owns a protected journal root");
    std::shared_ptr<chast::ControlCleanupJournal> journal;
    std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
    auto fail_next_published_checkpoint = std::make_shared<std::atomic<bool>>(false);
    auto retirement_checkpoint_failed = std::make_shared<std::atomic<bool>>(false);
    struct Publication {
        std::mutex mutex;
        std::condition_variable wake;
        std::vector<std::string> paths;
        std::vector<std::vector<std::string>> calls;
        std::vector<std::string> published_paths, blocked_paths;
        bool block_next = false, callback_blocked = false, release_callback = false;
        bool prepared = false;
        bool files_exist = false;
    };
    auto publication = std::make_shared<Publication>();
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
    const auto port = free_udp_port();
    auto host = start_host(port, dir, control, clipboard, &error, 1, {}, {}, [&](auto& config) {
        host_test::use_media(config);
        config.settings.tunnel_id = "durable-clipboard-tree-fixture";
        config.settings.keep_awake = false;
        config.settings.remove_wallpaper = false;
        config.clipboard_write_virtual_files = {};
        config.clipboard_write_files = [&, publication](const std::vector<std::string>& paths) {
            const auto sessions = journal ? journal->sessions() : std::vector<chast::ControlCleanupSession>{};
            const bool prepared = sessions.size() == 1 &&
                std::any_of(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& resource) {
                    return resource.kind == chast::ControlCleanupResourceKind::ClipboardStaging &&
                        resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CBP1");
                }) && std::any_of(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& resource) {
                    return resource.kind == chast::ControlCleanupResourceKind::ClipboardStaging &&
                        resource.prepared.size() >= 3 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 3, "CDA");
                });
            bool files_exist = !paths.empty();
            for (const auto& path : paths) files_exist = files_exist &&
                std::filesystem::exists(std::filesystem::path(std::u8string(path.begin(), path.end())));
            std::unique_lock lock(publication->mutex);
            publication->paths = paths;
            publication->calls.push_back(paths);
            publication->prepared = prepared;
            publication->files_exist = files_exist;
            if (publication->block_next) {
                publication->block_next = false;
                publication->callback_blocked = true;
                publication->blocked_paths = paths;
                publication->wake.notify_all();
                publication->wake.wait(lock, [&] { return publication->release_callback; });
                publication->callback_blocked = false;
            }
            // Model the externally visible clipboard write at callback return.
            // Cancellation can invalidate its result, but cannot stop a native
            // callback that has already entered the platform API.
            publication->published_paths = paths;
            return files_exist;
        };
        config.cleanup_coordinator_factory = [&](const chast::ControlCleanupStoreIdentity& identity, std::string* failure) {
            chast::ControlCleanupJournalOptions options;
            options.write_checkpoint = [fail_next_published_checkpoint, retirement_checkpoint_failed](auto point) {
                if (point == chast::ControlCleanupWritePoint::Published &&
                    fail_next_published_checkpoint->exchange(false)) {
                    retirement_checkpoint_failed->store(true);
                    return false;
                }
                return true;
            };
            journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure, std::move(options));
            if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal);
            return coordinator;
        };
    });
    check(host && journal && coordinator, "durable clipboard tree host starts with the trusted journal producer");
    if (!host || !journal || !coordinator) return;
    chast::ServerInfo info;
    auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
    check(viewer != nullptr, "durable clipboard tree viewer connects through QUIC");
    if (viewer) {
        check(wait_for([&] { return host->status().stats.clipboard_sent > 0; }, std::chrono::seconds(5)),
            "durable clipboard tree waits for the outbound baseline");
        const std::string bytes = "persistent clipboard bytes";
        std::array<uint8_t, 32> digest{};
        check(chast::sha256(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), digest),
            "durable clipboard payload digest is computed");
        chast::ClipboardContent list;
        list.seq = 1;
        list.formats.push_back({chast::ClipboardFormat::FileList,
            chast::encode_clipboard_file_list({{"payload.bin", bytes.size(), {}, false}})});
        check(viewer->send_clipboard_content(std::move(list)).ok(), "actual file list reaches HostServer");
        check(wait_for([&] {
            const auto sessions = journal->sessions();
            return sessions.size() == 1 && std::any_of(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& resource) {
                return resource.kind == chast::ControlCleanupResourceKind::ClipboardStaging &&
                    resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CBP1");
            });
        }, std::chrono::seconds(5)), "each received clipboard list has a durable generation barrier before offers");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        chast::FileOffer offer;
        offer.transfer_id = 7171;
        offer.size = bytes.size();
        offer.clipboard = true;
        offer.name = "payload.bin";
        offer.sha256 = digest;
        chast::FileAnswer answer;
        check(viewer->offer_file(offer).ok() && wait_for([&] { return viewer->take_file_answer(answer); },
                std::chrono::seconds(5)) && answer.code == chast::FileCode::Ok,
            "clipboard offer is accepted by its persistent file-tree receiver");
        chast::FileResult result;
        check(viewer->send_file_data(offer.transfer_id, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()).ok() &&
                viewer->finish_file_upload(offer.transfer_id).ok() &&
                wait_for([&] { return viewer->take_file_result(result); }, std::chrono::seconds(5)) && result.code == chast::FileCode::Ok,
            "persistent receiver durably verifies and publishes the clipboard payload");
        check(wait_for([&] { std::lock_guard lock(publication->mutex); return !publication->paths.empty(); }, std::chrono::seconds(5)),
            "the clipboard backend receives the published staging paths");
        {
            std::lock_guard lock(publication->mutex);
            check(publication->prepared && publication->files_exist,
                "tree/receiver/barrier preparations exist before the clipboard backend sees real payload paths");
        }
        // The viewer replaces its list inside the same session. The previous
        // generation must retire on its own: it no longer backs the host
        // clipboard, and waiting for the session would leak one staging tree
        // per replacement until the 64-entry staging limit refuses new lists.
        std::vector<std::string> first_paths;
        { std::lock_guard lock(publication->mutex); first_paths = publication->paths; }
        const std::string replacement_bytes = "replacement clipboard bytes";
        std::array<uint8_t, 32> replacement_digest{};
        check(chast::sha256(reinterpret_cast<const uint8_t*>(replacement_bytes.data()), replacement_bytes.size(), replacement_digest),
            "replacement clipboard payload digest is computed");
        chast::ClipboardContent replacement;
        replacement.seq = 2;
        replacement.formats.push_back({chast::ClipboardFormat::FileList,
            chast::encode_clipboard_file_list({{"replacement.bin", replacement_bytes.size(), {}, false}})});
        // Fail the first published journal checkpoint during the old tree's
        // retirement. The queued generation observation must recover it while
        // this session remains online.
        fail_next_published_checkpoint->store(true);
        check(viewer->send_clipboard_content(std::move(replacement)).ok(),
            "a replacement file list reaches the still-open session");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        chast::FileOffer replacement_offer;
        replacement_offer.transfer_id = 7172;
        replacement_offer.size = replacement_bytes.size();
        replacement_offer.clipboard = true;
        replacement_offer.name = "replacement.bin";
        replacement_offer.sha256 = replacement_digest;
        chast::FileAnswer replacement_answer;
        check(viewer->offer_file(replacement_offer).ok() &&
                wait_for([&] { return viewer->take_file_answer(replacement_answer); }, std::chrono::seconds(5)) &&
                replacement_answer.code == chast::FileCode::Ok,
            "the replacement list is accepted by its own persistent file-tree receiver");
        chast::FileResult replacement_result;
        check(viewer->send_file_data(replacement_offer.transfer_id,
                reinterpret_cast<const uint8_t*>(replacement_bytes.data()), replacement_bytes.size()).ok() &&
                viewer->finish_file_upload(replacement_offer.transfer_id).ok() &&
                wait_for([&] { return viewer->take_file_result(replacement_result); }, std::chrono::seconds(5)) &&
                replacement_result.code == chast::FileCode::Ok,
            "the replacement payload durably verifies and publishes");
        check(wait_for([&] {
            std::lock_guard lock(publication->mutex);
            return !publication->paths.empty() && publication->paths != first_paths;
        }, std::chrono::seconds(5)), "the replacement generation, not the retired one, backs the host clipboard");
        std::vector<std::string> replacement_paths;
        { std::lock_guard lock(publication->mutex); replacement_paths = publication->paths; }
        check(wait_for([&] {
            // The generation is being deleted while this runs, so a racing
            // query must report absence instead of throwing.
            return !first_paths.empty() && std::all_of(first_paths.begin(), first_paths.end(), [](const auto& path) {
                std::error_code ignored;
                return !std::filesystem::exists(std::filesystem::path(std::u8string(path.begin(), path.end())), ignored);
            });
        }, std::chrono::seconds(10)) && host->viewers().size() == 1,
            "the replaced generation deletes its own staging tree while the session stays admitted");
        check(retirement_checkpoint_failed->load(),
            "the replacement exercised a lost retirement checkpoint before the queued retry completed");
        const bool replacement_intact = !replacement_paths.empty() && std::all_of(replacement_paths.begin(), replacement_paths.end(),
            [](const auto& path) {
                std::error_code ignored;
                return std::filesystem::exists(std::filesystem::path(std::u8string(path.begin(), path.end())), ignored);
            });
        check(replacement_intact, "the replacement generation keeps its own staged payload");

        auto staging_barrier_count = [&] {
            const auto sessions = journal->sessions();
            if (sessions.size() != 1) return size_t{0};
            return static_cast<size_t>(std::count_if(sessions[0].resources.begin(), sessions[0].resources.end(),
                [](const auto& resource) {
                    return resource.kind == chast::ControlCleanupResourceKind::ClipboardStaging &&
                        resource.prepared.size() >= 4 &&
                        std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CBP1");
                }));
        };
        auto upload_clipboard_list = [&](uint64_t sequence, uint32_t transfer_id,
                                         const std::string& name, const std::string& bytes) {
            chast::ClipboardContent content;
            content.seq = sequence;
            content.formats.push_back({chast::ClipboardFormat::FileList,
                chast::encode_clipboard_file_list({{name, bytes.size(), {}, false}})});
            if (!viewer->send_clipboard_content(std::move(content)).ok() ||
                !wait_for([&] { return staging_barrier_count() >= sequence; }, std::chrono::seconds(5))) return false;
            std::array<uint8_t, 32> digest{};
            if (!chast::sha256(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), digest)) return false;
            chast::FileOffer offer;
            offer.transfer_id = transfer_id;
            offer.size = bytes.size();
            offer.clipboard = true;
            offer.name = name;
            offer.sha256 = digest;
            chast::FileAnswer answer;
            if (!viewer->offer_file(offer).ok() ||
                !wait_for([&] { return viewer->take_file_answer(answer); }, std::chrono::seconds(5)) ||
                answer.code != chast::FileCode::Ok) return false;
            chast::FileResult result;
            return viewer->send_file_data(transfer_id, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()).ok() &&
                viewer->finish_file_upload(transfer_id).ok() &&
                wait_for([&] { return viewer->take_file_result(result); }, std::chrono::seconds(5)) &&
                result.code == chast::FileCode::Ok;
        };
        auto staging_root = [](const std::vector<std::string>& paths) {
            if (paths.empty()) return std::filesystem::path{};
            return std::filesystem::path(std::u8string(paths.front().begin(), paths.front().end()))
                .parent_path().parent_path();
        };

        {
            std::lock_guard lock(publication->mutex);
            publication->block_next = true;
            publication->release_callback = false;
        }
        const std::string held_bytes = "publication callback still running";
        check(upload_clipboard_list(3, 7173, "held.bin", held_bytes),
            "a third persistent clipboard generation reaches its publication callback");
        const bool callback_entered = wait_for([&] {
            std::lock_guard lock(publication->mutex);
            return publication->callback_blocked;
        }, std::chrono::seconds(5));
        std::vector<std::string> blocked_paths;
        {
            std::lock_guard lock(publication->mutex);
            blocked_paths = publication->blocked_paths;
        }
        const auto blocked_root = staging_root(blocked_paths);
        check(callback_entered && !blocked_root.empty() && std::filesystem::exists(blocked_root),
            "the original staging generation remains present while its native publication callback is blocked");

        const std::string newest_bytes = "new list while publication is blocked";
        check(upload_clipboard_list(4, 7174, "newest.bin", newest_bytes),
            "a later file list and payload are accepted while the previous publication callback is running");
        bool callback_still_blocked = false;
        {
            std::lock_guard lock(publication->mutex);
            callback_still_blocked = publication->callback_blocked;
        }
        check(callback_still_blocked && std::filesystem::exists(blocked_root) &&
            host->viewers().size() == 1 && viewer->peer_alive(),
            "the retired generation stays pending behind its live callback without blocking the session");

        {
            std::lock_guard lock(publication->mutex);
            publication->release_callback = true;
            publication->wake.notify_all();
        }
        const bool newest_callback_started = wait_for([&] {
            std::lock_guard lock(publication->mutex);
            return publication->calls.size() >= 4;
        }, std::chrono::seconds(8));
        std::vector<std::string> newest_paths;
        {
            std::lock_guard lock(publication->mutex);
            if (publication->calls.size() >= 4) newest_paths = publication->calls[3];
        }
        const auto newest_root = staging_root(newest_paths);
        const bool newest_published = wait_for([&] {
            std::lock_guard lock(publication->mutex);
            return !newest_paths.empty() && publication->published_paths == newest_paths;
        }, std::chrono::seconds(8));
        check(newest_callback_started && newest_published && !newest_root.empty() &&
            wait_for([&] {
                std::error_code ignored;
                return !std::filesystem::exists(blocked_root, ignored);
            }, std::chrono::seconds(8)) && std::filesystem::exists(newest_root) &&
            host->viewers().size() == 1,
            "the old tree retires after callback exit while the replacement tree remains published online");

        host->set_permissions(chast::kPermissionAll & ~chast::kPermissionClipboard);
        check(wait_for([&] {
            std::error_code ignored;
            return (viewer->permissions() & chast::kPermissionClipboard) == 0 &&
                !std::filesystem::exists(newest_root, ignored);
        }, std::chrono::seconds(8)) && viewer->peer_alive() && host->viewers().size() == 1,
            "clipboard authorization revocation retires the persistent staging generation while the viewer stays online");
        const auto live_sessions = journal->sessions();
        check(live_sessions.size() == 1 && !live_sessions[0].ended && !live_sessions[0].verified(),
            "generation cleanup does not finalize or retire the original session transaction");

        host->set_permissions(chast::kPermissionAll);
        check(wait_for([&] { return (viewer->permissions() & chast::kPermissionClipboard) != 0; },
            std::chrono::seconds(5)), "clipboard authorization can be restored after persistent retirement");
        check(upload_clipboard_list(5, 7175, "restored.bin", "clipboard restored"),
            "a fresh persistent list succeeds after revocation and restoration");

        viewer->finish_client({}, std::chrono::seconds(1));
        viewer.reset();
        check(wait_for([&] { return host->viewers().empty(); }, std::chrono::seconds(5)),
            "persistent clipboard producer exits its viewer lifecycle");
        check(wait_for([&] {
            const auto sessions = journal->sessions();
            return sessions.size() == 1 && std::all_of(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& resource) {
                return resource.kind != chast::ControlCleanupResourceKind::ClipboardStaging ||
                    resource.disposition == chast::ControlCleanupDisposition::Verified;
            });
        }, std::chrono::seconds(8)), "actual clipboard tree, file, receive, and generation barrier settle independently");
    }
    host->stop();
    host.reset();
    coordinator.reset();
    journal.reset();
}

void durable_clipboard_virtual_flow(const std::filesystem::path& dir) {
    const auto root = dir / ("durable-clipboard-virtual-" + chast::random_token(16));
    std::string error;
    check(chast::harden_machine_state_directory(root.wstring(), &error),
        "virtual clipboard cleanup fixture owns a protected journal root");
    std::shared_ptr<chast::ControlCleanupJournal> journal;
    std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
    struct Call {
        std::vector<chast::ClipboardFileEntry> entries;
        bool finished = false;
        bool read_ok = false;
        std::vector<uint8_t> bytes;
    };
    struct Calls { std::mutex mutex; std::vector<std::shared_ptr<Call>> items; };
    auto calls = std::make_shared<Calls>();
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
    const auto port = free_udp_port();
    auto host = start_host(port, dir, control, clipboard, &error, 1, {}, {}, [&](auto& config) {
        host_test::use_media(config);
        config.settings.tunnel_id = "durable-clipboard-virtual-fixture";
        config.settings.keep_awake = false;
        config.settings.remove_wallpaper = false;
        // Exercise the production virtual-file branch without publishing to
        // the test machine's clipboard. The callback performs a real delayed
        // ClipboardVirtualFiles::Read through the HostServer QUIC pump.
        config.clipboard_write_files = {};
        config.clipboard_write_virtual_files = [calls](std::shared_ptr<chast::ClipboardVirtualFiles> files) {
            auto call = std::make_shared<Call>();
            if (files) call->entries = files->entries();
            { std::lock_guard lock(calls->mutex); calls->items.push_back(call); }
            std::vector<uint8_t> bytes;
            const bool read_ok = files && !call->entries.empty() && !call->entries[0].directory &&
                files->Read(0, 0, static_cast<uint32_t>(call->entries[0].size), bytes, nullptr);
            { std::lock_guard lock(calls->mutex); call->read_ok = read_ok; call->bytes = std::move(bytes); call->finished = true; }
            return read_ok;
        };
        config.cleanup_coordinator_factory = [&](const chast::ControlCleanupStoreIdentity& identity, std::string* failure) {
            journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure);
            if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal);
            return coordinator;
        };
    });
    check(host && journal && coordinator, "durable virtual clipboard host starts with a trusted producer");
    if (!host || !journal || !coordinator) return;
    chast::ServerInfo info;
    auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
    check(viewer != nullptr, "virtual clipboard viewer connects through QUIC");
    if (viewer) {
        check(wait_for([&] { return host->status().stats.clipboard_sent > 0; }, std::chrono::seconds(5)),
            "virtual clipboard fixture waits for the outbound baseline");
        auto send_list = [&](uint64_t sequence, const std::string& name, const std::string& bytes) {
            chast::ClipboardContent content;
            content.seq = sequence;
            content.formats.push_back({chast::ClipboardFormat::FileList,
                chast::encode_clipboard_file_list({{name, bytes.size(), {}, false}})});
            return viewer->send_clipboard_content(std::move(content)).ok();
        };
        const std::string first_bytes = "cancelled virtual read";
        check(send_list(1, "first.txt", first_bytes), "first remote virtual-file offer reaches the host");
        check(wait_for([&] { std::lock_guard lock(calls->mutex); return calls->items.size() >= 1; }, std::chrono::seconds(5)),
            "the default virtual-file path starts its delayed reader");
        std::shared_ptr<Call> first;
        { std::lock_guard lock(calls->mutex); if (!calls->items.empty()) first = calls->items[0]; }
        chast::ClipboardFileRead first_request;
        const bool first_requested = wait_for([&] { return viewer->take_clipboard_file_read(first_request); }, std::chrono::seconds(5));
        check(first_requested && first_request.generation == 1 && first_request.index == 0 &&
            first_request.offset == 0 && first_request.length == first_bytes.size(),
            "the delayed virtual reader requests the exact first generation and byte range");

        const std::string second_bytes = "replacement virtual payload";
        check(send_list(2, "second.txt", second_bytes),
            "a replacement virtual-file offer cancels the old delayed read while the session stays online");
        check(wait_for([&] { std::lock_guard lock(calls->mutex); return first && first->finished; }, std::chrono::seconds(5)) &&
            first && !first->read_ok,
            "the first remote reader reports cancellation instead of accepting a late response");
        chast::ClipboardFileData stale;
        stale.request_id = first_request.request_id;
        stale.generation = first_request.generation;
        stale.ok = true;
        stale.bytes.assign(first_bytes.begin(), first_bytes.end());
        check(viewer->send_clipboard_file_data(stale).ok(),
            "a late first-generation response can arrive after replacement without restoring the old offer");

        check(wait_for([&] { std::lock_guard lock(calls->mutex); return calls->items.size() >= 2; }, std::chrono::seconds(5)),
            "the replacement offer starts its own virtual reader");
        std::shared_ptr<Call> second;
        { std::lock_guard lock(calls->mutex); if (calls->items.size() >= 2) second = calls->items[1]; }
        chast::ClipboardFileRead second_request;
        const bool second_requested = wait_for([&] { return viewer->take_clipboard_file_read(second_request); }, std::chrono::seconds(5));
        check(second_requested && second_request.generation == 2 && second_request.index == 0 &&
            second_request.offset == 0 && second_request.length == second_bytes.size(),
            "the replacement reader requests only the new generation's exact byte range");
        chast::ClipboardFileData response;
        response.request_id = second_request.request_id;
        response.generation = second_request.generation;
        response.ok = true;
        response.bytes.assign(second_bytes.begin(), second_bytes.end());
        check(viewer->send_clipboard_file_data(response).ok(), "the viewer returns the replacement virtual-file bytes");
        check(wait_for([&] { std::lock_guard lock(calls->mutex); return second && second->finished; }, std::chrono::seconds(5)) &&
            second && second->read_ok && std::string(second->bytes.begin(), second->bytes.end()) == second_bytes,
            "the replacement remote bytes reach the virtual clipboard sink through the live session");
        check(host->viewers().size() == 1, "virtual-file replacement leaves the durable session online");
        viewer->finish_client({}, std::chrono::seconds(1));
        viewer.reset();
        check(wait_for([&] { return host->viewers().empty(); }, std::chrono::seconds(5)),
            "virtual clipboard producer exits after the delayed readers drain");
        check(wait_for([&] {
            const auto sessions = journal->sessions();
            return sessions.size() == 1 && sessions[0].verified();
        }, std::chrono::seconds(8)), "the original durable session settles after virtual-file cancellation and read completion");
        const auto sessions = journal->sessions();
        const size_t barriers = sessions.empty() ? 0 : static_cast<size_t>(std::count_if(
            sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& resource) {
                return resource.kind == chast::ControlCleanupResourceKind::ClipboardStaging &&
                    resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CBP1");
            }));
        check(barriers == 0, "the delayed virtual-file path creates no local staging tree or hidden cleanup participant");

        // The listener reuses its server session for the next viewer. The
        // prior viewer's clipboard sequence and cancellation cutoff must not
        // leak into this fresh sequence, which starts at generation 1 again.
        auto next_viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(next_viewer != nullptr, "the durable host admits a second sequential virtual-file session");
        if (next_viewer) {
            const std::string next_bytes = "fresh viewer generation one";
            chast::ClipboardContent next_content;
            next_content.seq = 1;
            next_content.formats.push_back({chast::ClipboardFormat::FileList,
                chast::encode_clipboard_file_list({{"next.txt", next_bytes.size(), {}, false}})});
            check(next_viewer->send_clipboard_content(std::move(next_content)).ok(),
                "the next viewer can announce generation 1 after the prior generation 2 was retired");
            check(wait_for([&] { std::lock_guard lock(calls->mutex); return calls->items.size() >= 3; },
                std::chrono::seconds(5)), "the fresh generation starts a new virtual-file reader");
            std::shared_ptr<Call> next_call;
            { std::lock_guard lock(calls->mutex); if (calls->items.size() >= 3) next_call = calls->items[2]; }
            chast::ClipboardFileRead next_request;
            const bool next_requested = wait_for([&] { return next_viewer->take_clipboard_file_read(next_request); },
                std::chrono::seconds(5));
            check(next_requested && next_request.generation == 1 && next_request.index == 0 &&
                next_request.offset == 0 && next_request.length == next_bytes.size(),
                "the next viewer's generation 1 request is not erased by the previous session cutoff");
            chast::ClipboardFileData next_response;
            next_response.request_id = next_request.request_id;
            next_response.generation = next_request.generation;
            next_response.ok = true;
            next_response.bytes.assign(next_bytes.begin(), next_bytes.end());
            check(next_viewer->send_clipboard_file_data(next_response).ok(),
                "the fresh viewer returns its generation 1 virtual-file bytes");
            check(wait_for([&] { std::lock_guard lock(calls->mutex); return next_call && next_call->finished; },
                std::chrono::seconds(5)) && next_call && next_call->read_ok &&
                std::string(next_call->bytes.begin(), next_call->bytes.end()) == next_bytes,
                "the second sequential session reads its own generation 1 bytes");
            next_viewer->finish_client({}, std::chrono::seconds(1));
            next_viewer.reset();
            check(wait_for([&] { return host->viewers().empty(); }, std::chrono::seconds(5)),
                "the second virtual-file producer exits cleanly");
        }
        check(wait_for([&] {
            const auto settled = journal->sessions();
            return settled.size() == 2 && std::all_of(settled.begin(), settled.end(),
                [](const auto& item) { return item.verified(); });
        }, std::chrono::seconds(8)), "both sequential virtual-file session transactions settle independently");
    }
    host->stop(); host.reset(); coordinator.reset(); journal.reset();
}

void durable_clipboard_ole_flow(const std::filesystem::path& dir) {
    const auto root = dir / ("durable-clipboard-ole-" + chast::random_token(16));
    std::string error;
    check(chast::harden_machine_state_directory(root.wstring(), &error),
        "durable OLE clipboard test owns a protected journal root");
    std::shared_ptr<chast::ControlCleanupJournal> journal;
    std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
    const auto port = free_udp_port();
    auto host = start_host(port, dir, control, clipboard, &error, 1, {}, {}, [&](auto& config) {
        host_test::use_media(config);
        config.settings.tunnel_id = "durable-clipboard-ole-fixture";
        config.settings.keep_awake = false;
        config.settings.remove_wallpaper = false;
        // Empty callbacks select ClipboardWorker's production VirtualClipboard
        // sink. OLE is isolated to the private station set up by main().
        config.clipboard_write_files = {};
        config.clipboard_write_virtual_files = {};
        config.cleanup_coordinator_factory = [&](const chast::ControlCleanupStoreIdentity& identity, std::string* failure) {
            journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure);
            if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal);
            return coordinator;
        };
    });
    check(host && journal && coordinator, "durable OLE host starts with the production clipboard sink");
    if (!host || !journal || !coordinator) return;
    chast::ServerInfo info;
    auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
    check(viewer != nullptr, "OLE clipboard viewer connects through QUIC");
    if (!viewer) return;
    check(wait_for([&] { return host->status().stats.clipboard_sent > 0; }, std::chrono::seconds(5)),
        "OLE fixture waits for the outbound clipboard baseline");

    const auto descriptor_format = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"FileGroupDescriptorW"));
    const auto contents_format = static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"FileContents"));
    auto wait_for_object = [&](const std::wstring& expected_name, IDataObject** result) {
        *result = nullptr;
        return wait_for([&] {
            IDataObject* candidate = nullptr;
            if (OleGetClipboard(&candidate) != S_OK || !candidate) return false;
            FORMATETC format{descriptor_format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
            STGMEDIUM medium{};
            bool matches = false;
            if (candidate->GetData(&format, &medium) == S_OK) {
                const auto* group = static_cast<const FILEGROUPDESCRIPTORW*>(GlobalLock(medium.hGlobal));
                matches = group && group->cItems == 1 && expected_name == group->fgd[0].cFileName;
                if (group) GlobalUnlock(medium.hGlobal);
                ReleaseStgMedium(&medium);
            }
            if (matches) *result = candidate;
            else candidate->Release();
            return matches;
        }, std::chrono::seconds(5));
    };
    auto open_stream = [&](IDataObject* object, IStream** stream) {
        *stream = nullptr;
        FORMATETC format{contents_format, nullptr, DVASPECT_CONTENT, 0, TYMED_ISTREAM};
        STGMEDIUM medium{};
        if (!object || object->GetData(&format, &medium) != S_OK || medium.tymed != TYMED_ISTREAM || !medium.pstm) return false;
        *stream = medium.pstm;
        medium.pstm = nullptr;
        medium.tymed = TYMED_NULL;
        ReleaseStgMedium(&medium);
        return true;
    };
    auto send_list = [&](uint64_t sequence, const std::string& name, const std::string& bytes) {
        chast::ClipboardContent content;
        content.seq = sequence;
        content.formats.push_back({chast::ClipboardFormat::FileList,
            chast::encode_clipboard_file_list({{name, bytes.size(), {}, false}})});
        return viewer->send_clipboard_content(std::move(content)).ok();
    };

    const std::string first_bytes = "cancelled native OLE read";
    check(send_list(1, "first-native.txt", first_bytes), "first virtual file list reaches the host");
    IDataObject* first_object = nullptr;
    check(wait_for_object(L"first-native.txt", &first_object),
        "the default native OLE sink publishes the first remote file descriptor");
    IStream* first_stream = nullptr;
    check(first_object && open_stream(first_object, &first_stream),
        "the first OLE data object exposes a delayed file stream");
    if (first_stream) {
        std::atomic<bool> replacement_sent{false};
        std::atomic<bool> stale_sent{false};
        std::atomic<bool> first_request_exact{false};
        std::thread responder([&] {
            chast::ClipboardFileRead request;
            if (!wait_for([&] { return viewer->take_clipboard_file_read(request); }, std::chrono::seconds(5))) return;
            first_request_exact = request.generation == 1 && request.index == 0 && request.offset == 0 &&
                request.length == first_bytes.size();
            const auto before = host->status().stats.clipboard_received;
            chast::ClipboardContent replacement;
            replacement.seq = 2;
            const std::string second_bytes = "replacement native OLE payload";
            replacement.formats.push_back({chast::ClipboardFormat::FileList,
                chast::encode_clipboard_file_list({{"second-native.txt", second_bytes.size(), {}, false}})});
            replacement_sent = viewer->send_clipboard_content(std::move(replacement)).ok();
            const bool host_observed_replacement = wait_for([&] {
                return host->status().stats.clipboard_received > before;
            }, std::chrono::seconds(5));
            if (host_observed_replacement) {
                chast::ClipboardFileData stale;
                stale.request_id = request.request_id;
                stale.generation = request.generation;
                stale.ok = true;
                stale.bytes.assign(first_bytes.begin(), first_bytes.end());
                stale_sent = viewer->send_clipboard_file_data(stale).ok();
            }
        });
        std::vector<char> bytes(first_bytes.size());
        ULONG read = 0;
        const HRESULT first_read = first_stream->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &read);
        responder.join();
        check(first_request_exact && replacement_sent && stale_sent,
            "the OLE stream requests generation 1 and tolerates a late response after replacement");
        check(FAILED(first_read) && read == 0,
            "replacing the remote offer cancels its in-flight native IStream read");
        first_stream->Release(); first_object->Release();
    }

    IDataObject* second_object = nullptr;
    check(wait_for_object(L"second-native.txt", &second_object),
        "replacement generation becomes the OLE clipboard object");
    IStream* second_stream = nullptr;
    check(second_object && open_stream(second_object, &second_stream),
        "replacement OLE data object exposes its own delayed stream");
    const std::string second_bytes = "replacement native OLE payload";
    if (second_stream) {
        std::atomic<bool> second_request_exact{false};
        std::thread responder([&] {
            chast::ClipboardFileRead request;
            if (!wait_for([&] { return viewer->take_clipboard_file_read(request); }, std::chrono::seconds(5))) return;
            second_request_exact = request.generation == 2 && request.index == 0 && request.offset == 0 &&
                request.length == second_bytes.size();
            chast::ClipboardFileData response;
            response.request_id = request.request_id;
            response.generation = request.generation;
            response.ok = true;
            response.bytes.assign(second_bytes.begin(), second_bytes.end());
            viewer->send_clipboard_file_data(response);
        });
        std::vector<char> bytes(second_bytes.size());
        ULONG read = 0;
        const HRESULT second_read = second_stream->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &read);
        responder.join();
        check(second_request_exact && second_read == S_OK && read == bytes.size() &&
            std::string(bytes.begin(), bytes.end()) == second_bytes,
            "the production OLE IStream reads replacement bytes through the live QUIC session");
        second_stream->Release();
    }
    if (second_object) second_object->Release();

    viewer->finish_client({}, std::chrono::seconds(1));
    viewer.reset();
    check(wait_for([&] { return host->viewers().empty(); }, std::chrono::seconds(5)),
        "OLE clipboard producer exits after its reader drains");
    check(wait_for([&] {
        const auto sessions = journal->sessions();
        return sessions.size() == 1 && sessions[0].verified();
    }, std::chrono::seconds(8)), "persistent original transaction settles after the native OLE read");
    const auto sessions = journal->sessions();
    const size_t staging_barriers = sessions.empty() ? 0 : static_cast<size_t>(std::count_if(
        sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& resource) {
            return resource.kind == chast::ControlCleanupResourceKind::ClipboardStaging &&
                resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CBP1");
        }));
    check(staging_barriers == 0,
        "the virtual OLE path stays separate from path-based ClipboardStaging ownership");
    host->stop(); host.reset();
}

void durable_clipboard_staging_flow(const std::filesystem::path& dir) {
    struct Observation {
        std::mutex mutex;
        bool prepared = false, files_exist = false, accepted = false;
        std::string error;
        std::vector<std::string> paths;
    };
    const auto root = dir / ("durable-clipboard-staging-ole-" + chast::random_token(16));
    std::string error;
    check(chast::harden_machine_state_directory(root.wstring(), &error),
        "staging/OLE clipboard test owns a protected journal root");
    std::shared_ptr<chast::ControlCleanupJournal> journal;
    std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
    auto observation = std::make_shared<Observation>();
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
    const auto port = free_udp_port();
    auto host = start_host(port, dir, control, clipboard, &error, 1, {}, {}, [&](auto& config) {
        host_test::use_media(config);
        config.settings.tunnel_id = "durable-clipboard-staging-ole-fixture";
        config.settings.keep_awake = false;
        config.settings.remove_wallpaper = false;
        config.clipboard_write_virtual_files = {};
        config.clipboard_write_files = [journal_ref = &journal, observation](const std::vector<std::string>& paths) {
            std::vector<chast::ClipboardFileEntry> entries;
            std::vector<std::string> files;
            std::string detail;
            if (!chast::collect_clipboard_files(paths, entries, files, &detail)) {
                std::lock_guard lock(observation->mutex);
                observation->error = detail;
                return false;
            }
            bool prepared = false;
            const auto sessions = *journal_ref ? (*journal_ref)->sessions() : std::vector<chast::ControlCleanupSession>{};
            for (const auto& session : sessions) {
                const bool barrier = std::any_of(session.resources.begin(), session.resources.end(), [](const auto& resource) {
                    return resource.kind == chast::ControlCleanupResourceKind::ClipboardStaging &&
                        resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CBP1");
                });
                const bool directory = std::any_of(session.resources.begin(), session.resources.end(), [](const auto& resource) {
                    return resource.kind == chast::ControlCleanupResourceKind::ClipboardStaging &&
                        resource.prepared.size() >= 3 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 3, "CDA");
                });
                prepared = prepared || (barrier && directory);
            }
            bool exists = !files.empty();
            for (const auto& path : files) exists = exists && std::filesystem::exists(
                std::filesystem::path(std::u8string(path.begin(), path.end())));
            bool accepted = prepared && exists && !files.empty();
            if (accepted) accepted = chast::write_clipboard_files(paths, &detail);
            {
                std::lock_guard lock(observation->mutex);
                observation->prepared = prepared;
                observation->files_exist = exists;
                observation->accepted = accepted;
                observation->error = detail;
                observation->paths = files;
            }
            return accepted;
        };
        config.cleanup_coordinator_factory = [&](const chast::ControlCleanupStoreIdentity& identity, std::string* failure) {
            journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure);
            if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal);
            return coordinator;
        };
    });
    check(host && journal && coordinator, "path-based clipboard host starts with a persistent cleanup journal");
    if (!host || !journal || !coordinator) return;
    chast::ServerInfo info;
    auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
    check(viewer != nullptr, "path-based clipboard viewer connects through QUIC");
    if (!viewer) { host->stop(); return; }
    check(wait_for([&] { return host->status().stats.clipboard_sent > 0; }, std::chrono::seconds(5)),
        "path-based OLE fixture waits for the outbound baseline");

    const std::string bytes = "durable staged bytes published through OLE";
    std::array<uint8_t, 32> digest{};
    check(chast::sha256(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), digest),
        "staged OLE payload digest is computed");
    chast::ClipboardContent content;
    content.seq = 1;
    content.formats.push_back({chast::ClipboardFormat::FileList,
        chast::encode_clipboard_file_list({{"staged-native.txt", bytes.size(), {}, false}})});
    check(viewer->send_clipboard_content(std::move(content)).ok(),
        "a path-based file list reaches the persistent HostServer staging path");
    check(wait_for([&] {
        const auto sessions = journal->sessions();
        return sessions.size() == 1 && std::any_of(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& resource) {
            return resource.kind == chast::ControlCleanupResourceKind::ClipboardStaging &&
                resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CBP1");
        });
    }, std::chrono::seconds(5)), "the durable generation barrier is recorded before the staged file offer");
    chast::FileOffer offer;
    offer.transfer_id = 8181;
    offer.size = bytes.size();
    offer.clipboard = true;
    offer.name = "staged-native.txt";
    offer.sha256 = digest;
    chast::FileAnswer answer;
    const bool accepted = viewer->offer_file(offer).ok() &&
        wait_for([&] { return viewer->take_file_answer(answer); }, std::chrono::seconds(5)) &&
        answer.code == chast::FileCode::Ok;
    check(accepted, "the persistent receiver accepts the path-based clipboard payload");
    chast::FileResult result;
    const bool uploaded = accepted && viewer->send_file_data(offer.transfer_id,
            reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()).ok() &&
        viewer->finish_file_upload(offer.transfer_id).ok() &&
        wait_for([&] { return viewer->take_file_result(result); }, std::chrono::seconds(5)) &&
        result.code == chast::FileCode::Ok;
    check(uploaded, "the payload is durably received and published into its staging tree");
    const bool publisher_ready = wait_for([&] {
        std::lock_guard lock(observation->mutex);
        return observation->accepted;
    }, std::chrono::seconds(8));
    check(publisher_ready, "the path-based clipboard publisher finishes its asynchronous staging callback");

    std::vector<std::string> staged_paths;
    {
        std::lock_guard lock(observation->mutex);
        staged_paths = observation->paths;
        check(observation->prepared && observation->files_exist && observation->accepted && staged_paths.size() == 1,
            "the system clipboard writer receives an existing path after durable tree and directory preparation");
    }
    bool clipboard_path_matches = false;
    bool clipboard_bytes_match = false;
    if (OpenClipboard(nullptr)) {
        const auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
        if (drop) {
            const UINT count = DragQueryFileW(drop, 0xffffffffu, nullptr, 0);
            for (UINT index = 0; index < count; ++index) {
                const UINT length = DragQueryFileW(drop, index, nullptr, 0);
                std::wstring wide(static_cast<size_t>(length) + 1, L'\0');
                if (!length || DragQueryFileW(drop, index, wide.data(), length + 1) != length) continue;
                wide.resize(length);
                const auto listed = std::filesystem::path(wide);
                std::error_code path_error;
                for (const auto& staged : staged_paths) {
                    const auto expected = std::filesystem::path(std::u8string(staged.begin(), staged.end()));
                    if (!std::filesystem::equivalent(listed, expected, path_error) || path_error) continue;
                    clipboard_path_matches = true;
                    HANDLE input = CreateFileW(listed.c_str(), GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                    const DWORD open_error = input == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
                    std::string received;
                    if (input != INVALID_HANDLE_VALUE) {
                        LARGE_INTEGER file_length{};
                        if (GetFileSizeEx(input, &file_length) && file_length.QuadPart >= 0 &&
                            static_cast<uint64_t>(file_length.QuadPart) <= bytes.size()) {
                            received.resize(static_cast<size_t>(file_length.QuadPart));
                            DWORD read = 0;
                            clipboard_bytes_match = received.empty() ||
                                (ReadFile(input, received.data(), static_cast<DWORD>(received.size()), &read, nullptr) &&
                                    read == received.size());
                            clipboard_bytes_match = clipboard_bytes_match && received == bytes;
                        }
                        CloseHandle(input);
                    }
                    if (!clipboard_bytes_match) std::printf("staged CF_HDROP bytes: open_error=%lu attributes=%lu size=%zu expected=%zu actual='%s'\n",
                        static_cast<unsigned long>(open_error), static_cast<unsigned long>(GetFileAttributesW(listed.c_str())),
                        received.size(), bytes.size(), received.c_str());
                    break;
                }
                if (clipboard_path_matches) break;
            }
        }
        CloseClipboard();
    }
    check(clipboard_path_matches, "the system CF_HDROP clipboard item resolves to the exact staged file");
    check(clipboard_bytes_match, "the staged path published to the system clipboard contains the uploaded bytes");
    if (OpenClipboard(nullptr)) { EmptyClipboard(); CloseClipboard(); }
    viewer->finish_client({}, std::chrono::seconds(1));
    viewer.reset();
    check(wait_for([&] { return host->viewers().empty(); }, std::chrono::seconds(5)),
        "the staged clipboard producer exits after the published path is cleared");
    check(wait_for([&] {
        const auto sessions = journal->sessions();
        return sessions.size() == 1 && sessions[0].verified();
    }, std::chrono::seconds(10)), "the staged clipboard transaction settles after its receiver and tree retire");
    const auto final_sessions = journal->sessions();
    const bool staging_terminal = final_sessions.size() == 1 && std::all_of(final_sessions[0].resources.begin(),
        final_sessions[0].resources.end(), [](const auto& resource) {
            return resource.kind != chast::ControlCleanupResourceKind::ClipboardStaging ||
                resource.disposition == chast::ControlCleanupDisposition::Verified;
        });
    check(staging_terminal, "every durable ClipboardStaging participant has its own terminal proof");
    host->stop(); host.reset(); coordinator.reset(); journal.reset();
}

void durable_denied_handshake(const std::filesystem::path& dir) {
    for (const unsigned max_viewers : {1u, 2u}) for (const unsigned fail_record : {3u, 15u}) {
        const auto root = dir / ("durable-veto-" + chast::random_token(16)); std::string error;
        if (!chast::harden_machine_state_directory(root.wstring(), &error)) { check(false, "veto root protected"); continue; }
        std::shared_ptr<chast::ControlCleanupJournal> journal;
        std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
        auto effects = std::make_shared<std::atomic<unsigned>>(0), writes = std::make_shared<std::atomic<unsigned>>(0);
        auto control = std::make_shared<ControlState>(); auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, max_viewers, {}, {}, [&](auto& config) {
            host_test::use_media(config); config.settings.tunnel_id = "durable-veto-fixture";
            config.settings.keep_awake = true; config.settings.remove_wallpaper = false;
            config.observed_power_request_factory = [effects](bool display, std::string* error, chast::PowerRequestObserver observer) {
                return chast::create_observed_session_power_request(display, error, std::move(observer), [effects](const auto& intent) {
                    ++*effects;
                    return chast::PowerRequestApiReturn{intent.api == chast::PowerRequestApi::Create ? 0x1234u : 1u, ERROR_SUCCESS};
                });
            };
            config.dry_run_input_observer = [effects](const INPUT&) { ++*effects; };
            config.cleanup_coordinator_factory = [&](const chast::ControlCleanupStoreIdentity& identity, std::string* failure) {
                chast::ControlCleanupJournalOptions options;
                options.write_checkpoint = [writes, fail_record](auto point) {
                    return point != chast::ControlCleanupWritePoint::Published || ++*writes != fail_record;
                };
                journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure, std::move(options));
                if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal);
                return coordinator;
            };
        });
        check(host && journal, "actual veto host starts with isolated injected publication failure");
        if (!host || !journal) continue;
        chast::ServerInfo info; auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(!viewer && effects->load() == 0, "preparation/application publication failure invokes no input or power backend");
        if (viewer) viewer->finish_client({}, std::chrono::seconds(1));
        check(wait_for([&] { const auto sessions = journal->sessions(); return sessions.size() == 1 && sessions[0].verified(); },
            std::chrono::seconds(5)), "actual refused or unannounced handshake preserves and retires its original durable owner");
        auto replacement = connect_viewer(port, host->status().fingerprint, &info, &error, chast::SessionMode::FileTransfer);
        check(replacement != nullptr, "a recovered unsubmitted handshake does not permanently block the next actual admission");
        if (replacement) replacement->finish_client({}, std::chrono::seconds(1));
        host->stop(); host.reset();
        check(wait_for([&] { const auto sessions = journal->sessions(); return sessions.size() == 2 &&
            std::all_of(sessions.begin(), sessions.end(), [](const auto& s) { return s.verified(); }); }, std::chrono::seconds(5)),
            "both original contexts settle independently after the replacement connection closes");
        coordinator.reset(); journal.reset();
    }
}

void durable_input_result_retry(const std::filesystem::path& dir) {
    for (const unsigned max_viewers : {1u, 2u})
    for (const auto point : {chast::ControlCleanupWritePoint::Written, chast::ControlCleanupWritePoint::Published}) {
        const auto root = dir / ("durable-input-retry-" + chast::random_token(16)); std::string error;
        if (!chast::harden_machine_state_directory(root.wstring(), &error)) { check(false, "input retry root protected"); continue; }
        auto fault = std::make_shared<std::atomic<bool>>(false);
        auto downs = std::make_shared<std::atomic<unsigned>>(0), ups = std::make_shared<std::atomic<unsigned>>(0);
        std::shared_ptr<chast::ControlCleanupJournal> journal;
        std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
        auto control = std::make_shared<ControlState>(); auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, max_viewers,
            [fault, downs, ups](const chast::InputSideEffectIntent& intent) {
                if (!intent.cleanup) { ++*downs; fault->store(true); } else ++*ups;
                return chast::DryRunInputApiResult{1, ERROR_SUCCESS};
            }, {}, [&](auto& config) {
                host_test::use_media(config); config.settings.tunnel_id = "durable-input-retry-fixture";
                config.settings.keep_awake = false; config.settings.remove_wallpaper = false;
                config.cleanup_coordinator_factory = [&](const chast::ControlCleanupStoreIdentity& identity, std::string* failure) {
                    chast::ControlCleanupJournalOptions options;
                    options.write_checkpoint = [fault, point](auto at) { return !fault->load() || at != point; };
                    journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure, std::move(options));
                    if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal);
                    return coordinator;
                };
            });
        if (!host || !journal || !coordinator) { check(false, "actual input retry host starts"); continue; }
        chast::ServerInfo info; auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(viewer != nullptr, "actual durable input fault viewer handshakes in both listener modes");
        if (viewer) {
            chast::InputEvent key; key.kind = chast::InputKind::Key; key.key = {chast::KeyAction::Down, 0x04};
            check(viewer->send_input(key).ok() && wait_for([&] { return downs->load() == 1; }, std::chrono::seconds(5)),
                "actual original input API returns before its injected result-write failure");
            viewer->finish_client({}, std::chrono::seconds(1)); viewer.reset();
        }
        host->stop(); host.reset();
        check(downs->load() == 1 && ups->load() == 0 && coordinator->retained() == 1 && !journal->sessions()[0].verified(),
            "joined viewer/listener retains unknown input cleanup while storage is unavailable");
        fault->store(false);
        check(wait_for([&] { return coordinator->retained() == 0; }, std::chrono::seconds(7)) &&
            downs->load() == 1 && ups->load() == 1 && journal->sessions()[0].verified(),
            "coordinator reconciles the original return and releases the retained key after listener destruction");
        coordinator.reset(); journal.reset();
    }
}

void durable_wallpaper_result_retry(const std::filesystem::path& dir) {
    for (const unsigned max_viewers : {1u, 2u})
    for (const auto api : {chast::WallpaperApi::Remove, chast::WallpaperApi::Restore})
    for (const auto point : {chast::ControlCleanupWritePoint::Written, chast::ControlCleanupWritePoint::Published}) {
        const auto root = dir / ("durable-wallpaper-retry-" + chast::random_token(16)); std::string error;
        if (!chast::harden_machine_state_directory(root.wstring(), &error)) { check(false, "wallpaper host root protected"); continue; }
        auto fault = std::make_shared<std::atomic<bool>>(false), exact = std::make_shared<std::atomic<bool>>(true);
        auto fault_reached = std::make_shared<std::atomic<bool>>(false);
        auto removes = std::make_shared<std::atomic<unsigned>>(0), restores = std::make_shared<std::atomic<unsigned>>(0);
        auto current = std::make_shared<std::wstring>(L"original-host-wallpaper.jpg"); auto mutex = std::make_shared<std::mutex>();
        std::shared_ptr<chast::ControlCleanupJournal> journal; std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
        auto control = std::make_shared<ControlState>(); auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, max_viewers, {}, {}, [&](auto& config) {
            host_test::use_media(config); config.settings.tunnel_id = "durable-wallpaper-fixture";
            config.settings.keep_awake = false; config.settings.remove_wallpaper = true; config.settings.wallpaper_state.clear();
            config.cleanup_coordinator_factory = [&](const chast::ControlCleanupStoreIdentity& identity, std::string* failure) {
                chast::ControlCleanupJournalOptions options;
                options.write_checkpoint = [fault, fault_reached, point](auto at) {
                    if (!fault->load()) return true;
                    if (!fault_reached->load() && at == point) { fault_reached->store(true); return false; }
                    return !(fault_reached->load() && at == chast::ControlCleanupWritePoint::Written);
                };
                journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure, std::move(options));
                if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal); return coordinator;
            };
            config.observed_wallpaper_api = [&, fault, exact, current, mutex, removes, restores, api](const auto& i) {
                std::vector<uint8_t> bytes; std::string local; bool prepared = false;
                if (chast::encode_control_cleanup_wallpaper_intent(i, bytes, &local)) for (const auto& s : journal->sessions())
                    for (const auto& r : s.resources) if (r.kind == chast::ControlCleanupResourceKind::Wallpaper && r.id >= 64 &&
                        r.effect_pending && r.effect_sequence == i.sequence && r.effect_intent == bytes) prepared = true;
                if (!prepared) exact->store(false);
                std::lock_guard lock(*mutex);
                if (i.api == chast::WallpaperApi::Capture || i.api == chast::WallpaperApi::QueryCurrent) return chast::WallpaperApiReturn{2, 0, *current};
                if (i.api == chast::WallpaperApi::Remove) { ++*removes; current->clear(); }
                else { ++*restores; *current = i.target; }
                if (i.api == api) fault->store(true);
                return chast::WallpaperApiReturn{2, 0, {}};
            };
        });
        check(host && journal, "actual wallpaper host starts with isolated durable producer and synthetic SPI"); if (!host || !journal) continue;
        chast::ServerInfo info; auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(viewer != nullptr, "actual wallpaper viewer handshakes in both listener modes");
        if (viewer) {
            check(wait_for([&] { return removes->load() == 1; }, std::chrono::seconds(5)), "actual original wallpaper removal executes after its exact durable intent");
            viewer->finish_client({}, std::chrono::seconds(1)); viewer.reset();
        }
        if (api == chast::WallpaperApi::Restore) check(wait_for([&] { return restores->load() == 1; }, std::chrono::seconds(5)),
            "last actual viewer releases its original lease before the restore result failure");
        host->stop(); host.reset();
        check(exact->load() && removes->load() == 1 && fault->load() && fault_reached->load() && coordinator->retained() == 1 && !journal->sessions()[0].verified(),
            "destroyed viewer/listener retains original wallpaper and membership evidence while storage is unavailable");
        fault->store(false);
        check(wait_for([&] { return coordinator->retained() == 0; }, std::chrono::seconds(7)) && removes->load() == 1 && restores->load() == 1 &&
            exact->load() && journal->sessions()[0].verified(),
            "background coordinator saves the original wallpaper return and restores exactly once after listener destruction");
        coordinator.reset(); journal.reset();
    }
}
void durable_wallpaper_shared_viewers(const std::filesystem::path& dir) {
    const auto root = dir / ("durable-wallpaper-shared-" + chast::random_token(16)); std::string error;
    if (!chast::harden_machine_state_directory(root.wstring(), &error)) { check(false, "shared wallpaper host root protected"); return; }
    std::shared_ptr<chast::ControlCleanupJournal> journal; std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
    auto current = std::make_shared<std::wstring>(L"shared-original.jpg"); auto mutex = std::make_shared<std::mutex>();
    auto removes = std::make_shared<std::atomic<unsigned>>(0), restores = std::make_shared<std::atomic<unsigned>>(0);
    auto fail = std::make_shared<std::atomic<bool>>(false);
    auto control = std::make_shared<ControlState>(); auto clipboard = std::make_shared<ClipboardState>(); clipboard->close(); const auto port = free_udp_port();
    auto host = start_host(port, dir, control, clipboard, &error, 2, {}, {}, [&](auto& config) {
        host_test::use_media(config); config.settings.tunnel_id = "durable-wallpaper-shared";
        config.settings.keep_awake = false; config.settings.remove_wallpaper = true; config.settings.wallpaper_state.clear();
        config.cleanup_coordinator_factory = [&](const auto& identity, auto* failure) {
            journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure);
            if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal); return coordinator;
        };
        config.observed_wallpaper_api = [current, mutex, removes, restores, fail](const auto& i) {
            std::lock_guard lock(*mutex);
            if (i.api == chast::WallpaperApi::Capture || i.api == chast::WallpaperApi::QueryCurrent) return chast::WallpaperApiReturn{2, 0, *current};
            if (i.api == chast::WallpaperApi::Remove) { ++*removes; current->clear(); return chast::WallpaperApiReturn{2, 0, {}}; }
            if (fail->load()) return chast::WallpaperApiReturn{0, ERROR_ACCESS_DENIED, {}};
            ++*restores; *current = i.target; return chast::WallpaperApiReturn{2, 0, {}};
        };
    });
    check(host && journal, "actual shared wallpaper listener starts"); if (!host || !journal) return;
    chast::ServerInfo info; auto first = connect_viewer(port, host->status().fingerprint, &info, &error);
    check(first && wait_for([&] { return removes->load() == 1; }, std::chrono::seconds(5)), "first actual viewer owns the one original baseline");
    const auto original_sessions = journal->sessions();
    const std::string original_session = original_sessions.size() == 1 ? original_sessions[0].context.session_id : std::string{};
    const uint64_t original_connection = original_sessions.size() == 1 ? original_sessions[0].context.connection_id : 0;
    check(!original_session.empty() && original_connection != 0, "first actual wallpaper viewer has its original durable context before the second joins");
    const auto membership = [&](const chast::ControlCleanupResource& r) {
        return r.kind == chast::ControlCleanupResourceKind::Wallpaper && r.id >= 64 && r.prepared.size() >= 4 &&
            r.prepared[0] == 'C' && r.prepared[1] == 'W' && r.prepared[2] == 'S' && r.prepared[3] == '1';
    };
    const auto baseline_record = [](const chast::ControlCleanupResource& r) {
        return r.kind == chast::ControlCleanupResourceKind::Wallpaper && r.id >= 64 && r.prepared.size() >= 44 &&
            r.prepared[0] == 'C' && r.prepared[1] == 'W' && r.prepared[2] == 'L' && r.prepared[3] == '1';
    };
    std::string baseline_nonce;
    if (original_sessions.size() == 1) for (const auto& r : original_sessions[0].resources)
        if (baseline_record(r)) baseline_nonce.assign(r.prepared.begin() + 12, r.prepared.begin() + 44);
    auto second = connect_viewer(port, host->status().fingerprint, &info, &error);
    const auto has_second_membership = [&] {
        const auto sessions = journal->sessions();
        if (sessions.size() != 2 || baseline_nonce.empty()) return false;
        const auto target = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context.session_id != original_session; });
        if (target == sessions.end() || target->context.connection_id == original_connection ||
            std::count_if(target->resources.begin(), target->resources.end(), membership) != 1 ||
            std::any_of(target->resources.begin(), target->resources.end(), baseline_record)) return false;
        const auto r = std::find_if(target->resources.begin(), target->resources.end(), membership);
        return std::search(r->prepared.begin(), r->prepared.end(), original_session.begin(), original_session.end()) != r->prepared.end() &&
            std::search(r->prepared.begin(), r->prepared.end(), baseline_nonce.begin(), baseline_nonce.end()) != r->prepared.end();
    };
    const bool second_prepared = second && wait_for(has_second_membership, std::chrono::seconds(5));
    if (!second_prepared) for (const auto& s : journal->sessions()) {
        std::printf("     wallpaper session %s (%zu resources)\n", s.context.session_id.c_str(), s.resources.size());
        for (const auto& r : s.resources) std::printf("     resource %llu kind %u prepared %.4s\n",
            static_cast<unsigned long long>(r.id), static_cast<unsigned>(r.kind), r.prepared.empty() ? "" : reinterpret_cast<const char*>(r.prepared.data()));
    }
    check(second_prepared,
        "second actual viewer has its own durable membership on the first original baseline");
    if (first) { first->finish_client({}, std::chrono::seconds(1)); first.reset(); }
    const auto original_pending = [&] { const auto sessions = journal->sessions();
        const auto original = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context.session_id == original_session; });
        return original != sessions.end() && !original->verified(); };
    check(wait_for([&] { return host->viewers().size() == 1; }, std::chrono::seconds(5)) && restores->load() == 0 && original_pending(),
        "first actual viewer departure cannot restore the second viewer's wallpaper or settle the original baseline");
    fail->store(true); if (second) { second->finish_client({}, std::chrono::seconds(1)); second.reset(); }
    host->stop(); host.reset();
    const auto pending_sessions = journal->sessions();
    check(pending_sessions.size() == 2 && std::none_of(pending_sessions.begin(), pending_sessions.end(), [](const auto& s) { return s.verified(); }),
        "last viewer restoration failure preserves both original contexts after listener destruction");
    fail->store(false);
    const bool completed = wait_for([&] { return coordinator->retained() == 0; }, std::chrono::seconds(7));
    const auto final_sessions = journal->sessions();
    check(completed && removes->load() == 1 && restores->load() == 1 && final_sessions.size() == 2 &&
        std::all_of(final_sessions.begin(), final_sessions.end(), [](const auto& s) { return s.verified(); }),
        "one original restoration completes both independent actual viewer obligations");
    coordinator.reset(); journal.reset();
}
void durable_wallpaper_legacy_boundaries(const std::filesystem::path& dir) {
    for (const bool legacy_evidence : {false, true}) for (const unsigned max_viewers : {1u, 2u}) {
        const auto root = dir / ("durable-wallpaper-legacy-" + chast::random_token(16)); std::string error;
        if (!chast::harden_machine_state_directory(root.wstring(), &error)) { check(false, "legacy wallpaper fixture root protected"); continue; }
        const auto backup = dir / (root.filename().string() + ".legacy-wallpaper.backup");
        const std::string saved = "unmigrated original wallpaper recovery evidence\n";
        if (legacy_evidence) {
            std::ofstream file(backup, std::ios::binary); file << saved; file.close();
            if (!file) { check(false, "legacy wallpaper fixture evidence saved"); continue; }
        }
        std::shared_ptr<chast::ControlCleanupJournal> journal; std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
        auto legacy_calls = std::make_shared<std::atomic<unsigned>>(0), observed_calls = std::make_shared<std::atomic<unsigned>>(0);
        auto diagnosed = std::make_shared<std::atomic<bool>>(false);
        auto control = std::make_shared<ControlState>(); auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, max_viewers, {}, {}, [&](auto& config) {
            host_test::use_media(config); config.settings.tunnel_id = "durable-wallpaper-legacy";
            config.settings.keep_awake = false; config.settings.remove_wallpaper = true; config.settings.wallpaper_state = backup.string();
            config.cleanup_coordinator_factory = [&](const auto& identity, auto* failure) {
                journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure);
                if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal); return coordinator;
            };
            config.wallpaper_remover = [legacy_calls](auto*) { ++*legacy_calls; return std::unique_ptr<chast::WallpaperRemoval>{}; };
            if (legacy_evidence) config.observed_wallpaper_api = [observed_calls](const auto&) {
                ++*observed_calls; return chast::WallpaperApiReturn{2, 0, {}};
            };
            config.log = [diagnosed, legacy_evidence](const std::string& line) {
                std::printf("     host: %s\n", line.c_str());
                if (line.find(legacy_evidence ? "legacy wallpaper recovery evidence remains" :
                    "custom wallpaper backend does not provide a durable observer") != std::string::npos) diagnosed->store(true);
            };
        });
        if (!host || !journal) std::printf("     legacy wallpaper startup: %s\n", error.c_str());
        check(host && journal, "durable wallpaper listener starts while preserving legacy evidence and observer requirements");
        if (!host || !journal) continue;
        chast::ServerInfo info; auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(viewer && wait_for([&] { return diagnosed->load() && !journal->sessions().empty(); }, std::chrono::seconds(5)),
            "actual viewer gets an explicit diagnosis when legacy recovery or a missing observer vetoes wallpaper startup");
        if (viewer) { viewer->finish_client({}, std::chrono::seconds(1)); viewer.reset(); }
        host->stop(); host.reset();
        check(wait_for([&] { return coordinator->retained() == 0; }, std::chrono::seconds(5)) && legacy_calls->load() == 0 &&
            observed_calls->load() == 0 && journal->sessions().size() == 1 && journal->sessions()[0].verified(),
            "unused new wallpaper scope retires without any legacy factory or observed SPI call");
        std::ifstream evidence(backup, std::ios::binary);
        check(legacy_evidence ? (evidence && std::string(std::istreambuf_iterator<char>(evidence), {}) == saved) : !evidence,
            "old wallpaper evidence is preserved byte for byte and unused startup creates no backup");
        coordinator.reset(); journal.reset();
    }
}
void durable_power_result_retry(const std::filesystem::path& dir) {
    for (const unsigned max_viewers : {1u, 2u})
    for (const auto api : {chast::PowerRequestApi::Create, chast::PowerRequestApi::Close})
    for (const auto point : {chast::ControlCleanupWritePoint::Written, chast::ControlCleanupWritePoint::Published}) {
        const auto root = dir / ("durable-power-retry-" + chast::random_token(16)); std::string error;
        if (!chast::harden_machine_state_directory(root.wstring(), &error)) { check(false, "power retry root protected"); continue; }
        auto fault = std::make_shared<std::atomic<bool>>(false), first = std::make_shared<std::atomic<bool>>(false);
        auto creates = std::make_shared<std::atomic<unsigned>>(0), closes = std::make_shared<std::atomic<unsigned>>(0);
        auto exact = std::make_shared<std::atomic<bool>>(true);
        std::shared_ptr<chast::ControlCleanupJournal> journal;
        std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
        auto control = std::make_shared<ControlState>(); auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, max_viewers, {}, {}, [&](auto& config) {
            host_test::use_media(config); config.settings.tunnel_id = "durable-power-retry-fixture";
            config.settings.keep_awake = true; config.settings.remove_wallpaper = false;
            config.cleanup_coordinator_factory = [&](const chast::ControlCleanupStoreIdentity& identity, std::string* failure) {
                chast::ControlCleanupJournalOptions options;
                options.write_checkpoint = [fault, first, point](auto at) {
                    if (!fault->load()) return true;
                    if (!first->load() && at == point) { first->store(true); return false; }
                    return !(first->load() && at == chast::ControlCleanupWritePoint::Written);
                };
                journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure, std::move(options));
                if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal);
                return coordinator;
            };
            config.observed_power_request_factory = [&, fault, creates, closes, exact, api](bool display, std::string* failure, chast::PowerRequestObserver observer) {
                return chast::create_observed_session_power_request(display, failure, std::move(observer), [&, fault, creates, closes, exact, api](const auto& i) {
                    std::vector<uint8_t> bytes; std::string local; const auto states = journal->sessions();
                    if (!chast::encode_control_cleanup_power_intent(i, bytes, &local) || states.size() != 1 ||
                        std::none_of(states[0].resources.begin(), states[0].resources.end(), [&](const auto& r) {
                            return r.kind == chast::ControlCleanupResourceKind::Power && r.id >= 64 && r.effect_pending &&
                                r.effect_sequence == i.sequence && r.effect_intent == bytes;
                        })) exact->store(false);
                    if (i.api == chast::PowerRequestApi::Create) ++*creates;
                    if (i.api == chast::PowerRequestApi::Close) ++*closes;
                    if (i.api == api) fault->store(true);
                    return chast::PowerRequestApiReturn{i.api == chast::PowerRequestApi::Create ? 0x707u : 1u, ERROR_SUCCESS};
                });
            };
        });
        if (!host || !journal || !coordinator) { check(false, "actual power retry host starts"); continue; }
        chast::ServerInfo info; auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(viewer && wait_for([&] { return creates->load() == 1; }, std::chrono::seconds(5)),
            "actual QUIC power object is durably prepared before the original Create API callback");
        if (viewer) { viewer->finish_client({}, std::chrono::seconds(1)); viewer.reset(); }
        host->stop(); host.reset();
        check(first->load() && creates->load() == 1 && closes->load() == (api == chast::PowerRequestApi::Close ? 1u : 0u) &&
            coordinator->retained() == 1 && !journal->sessions()[0].verified(),
            "power result write failure retains its original object after viewer and listener destruction");
        fault->store(false);
        // The provider must not re-arm a Close fault for the Create-failure
        // case, and a lost Close result must never invoke Close again.
        check(wait_for([&] { return coordinator->retained() == 0; }, std::chrono::seconds(7)) &&
            creates->load() == 1 && closes->load() == 1 && exact->load() && journal->sessions()[0].verified(),
            "original power return reconciles and exactly one Close settles its object and scope in the background");
        coordinator.reset(); journal.reset();
    }
}

void durable_custom_power_requires_observer(const std::filesystem::path& dir) {
    for (const unsigned max_viewers : {1u, 2u}) {
        const auto root = dir / ("durable-power-custom-" + chast::random_token(16)); std::string error;
        if (!chast::harden_machine_state_directory(root.wstring(), &error)) { check(false, "custom power root protected"); continue; }
        auto legacy_calls = std::make_shared<std::atomic<unsigned>>(0);
        std::shared_ptr<chast::ControlCleanupJournal> journal;
        std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
        auto control = std::make_shared<ControlState>(); auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, max_viewers, {}, {}, [&](auto& config) {
            host_test::use_media(config); config.settings.tunnel_id = "durable-power-custom-fixture";
            config.settings.keep_awake = true; config.settings.remove_wallpaper = false;
            config.power_request_factory = [legacy_calls](bool, std::string*) -> std::unique_ptr<chast::ISessionPowerRequest> {
                ++*legacy_calls; return {};
            };
            config.cleanup_coordinator_factory = [&](const chast::ControlCleanupStoreIdentity& identity, std::string* failure) {
                journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure);
                if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal);
                return coordinator;
            };
        });
        if (!host || !journal || !coordinator) { check(false, "custom power durable host starts"); continue; }
        chast::ServerInfo info; auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(viewer != nullptr, "custom legacy power backend does not prevent unrelated durable desktop admission");
        if (viewer) { viewer->finish_client({}, std::chrono::seconds(1)); viewer.reset(); }
        host->stop(); host.reset();
        check(wait_for([&] { const auto states = journal->sessions(); return states.size() == 1 && states[0].verified(); },
            std::chrono::seconds(5)) && legacy_calls->load() == 0, "durable host refuses custom legacy power factory and retires its unused original object");
        const auto states = journal->sessions();
        check(states.size() == 1 && std::any_of(states[0].resources.begin(), states[0].resources.end(), [](const auto& r) {
            return r.kind == chast::ControlCleanupResourceKind::Power && r.id >= 64 && r.effect_sequence == 0 &&
                !r.effect_pending && r.disposition == chast::ControlCleanupDisposition::Verified;
        }), "no legacy or native power API executes without the configured observer capability");
        coordinator.reset(); journal.reset();
    }
}

void durable_block_result_retry(const std::filesystem::path& dir) {
    for (const unsigned max_viewers : {1u, 2u}) for (const bool fail_block : {true, false})
    for (const auto point : {chast::ControlCleanupWritePoint::Written, chast::ControlCleanupWritePoint::Published}) {
        const auto root = dir / ("durable-block-retry-" + chast::random_token(16)); std::string error;
        if (!chast::harden_machine_state_directory(root.wstring(), &error)) { check(false, "block retry root protected"); continue; }
        auto fault = std::make_shared<std::atomic<bool>>(false), fired = std::make_shared<std::atomic<bool>>(false);
        auto exact = std::make_shared<std::atomic<bool>>(true);
        auto downs = std::make_shared<std::atomic<unsigned>>(0), ups = std::make_shared<std::atomic<unsigned>>(0);
        auto original_thread = std::make_shared<std::atomic<DWORD>>(0);
        std::shared_ptr<chast::ControlCleanupJournal> journal;
        std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
        auto control = std::make_shared<ControlState>(); auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, max_viewers, {}, {}, [&](auto& config) {
            host_test::use_media(config); config.settings.tunnel_id = "durable-block-retry-fixture";
            config.settings.keep_awake = false; config.settings.remove_wallpaper = false;
            config.cleanup_coordinator_factory = [&](const chast::ControlCleanupStoreIdentity& identity, std::string* failure) {
                chast::ControlCleanupJournalOptions options; options.write_checkpoint = [fault, fired, point](auto at) {
                    if (!fault->load()) return true;
                    if (!fired->load() && at == point) { fired->store(true); return false; }
                    return !(fired->load() && at == chast::ControlCleanupWritePoint::Written);
                };
                journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure, std::move(options));
                if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal);
                return coordinator;
            };
            config.observed_block_input_api = [&, fault, exact, downs, ups, original_thread, fail_block](const auto& i) {
                std::vector<uint8_t> bytes; std::string local; const auto states = journal->sessions();
                if (!original_thread->load()) original_thread->store(GetCurrentThreadId());
                if (original_thread->load() != GetCurrentThreadId() || i.thread.thread_id != GetCurrentThreadId() ||
                    !chast::encode_control_cleanup_block_input_intent(i, bytes, &local) || states.size() != 1 ||
                    std::none_of(states[0].resources.begin(), states[0].resources.end(), [&](const auto& r) {
                        return r.kind == chast::ControlCleanupResourceKind::BlockInput && r.id >= 64 && r.effect_pending &&
                            r.effect_sequence == i.sequence && r.effect_intent == bytes;
                    })) exact->store(false);
                if (i.block) ++*downs; else ++*ups;
                if (i.block == fail_block) fault->store(true);
                return chast::BlockInputApiReturn{2, 0, {}};
            };
        });
        if (!host || !journal || !coordinator) { check(false, "actual durable block host starts"); continue; }
        chast::ServerInfo info; auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(viewer != nullptr, "actual durable block viewer handshakes in both listener modes");
        if (viewer) {
            chast::HostControlResult result;
            check(viewer->request_host_action(chast::HostAction::BlockInput, true).ok() &&
                take_result(*viewer, chast::HostAction::BlockInput, result, std::chrono::seconds(5)) &&
                result.code == (fail_block ? chast::HostActionCode::Failed : chast::HostActionCode::Ok),
                "original block API is acknowledged only after its own durable result");
            if (fail_block) {
                check(wait_for([&] { return !viewer->peer_alive(); }, std::chrono::seconds(5)),
                    "lost block result closes ordinary desktop work while preserving the original thread");
                auto denied = connect_viewer(port, host->status().fingerprint, &info, &error);
                check(!denied && error.find("previous input cleanup is unresolved") != std::string::npos,
                    "actual pending block result refuses another desktop instead of losing its unknown obligation");
                if (denied) denied->finish_client({}, std::chrono::seconds(1));
            }
            viewer->finish_client({}, std::chrono::seconds(1)); viewer.reset();
        }
        host->stop(); host.reset();
        const auto pending = journal->sessions();
        check(fired->load() && downs->load() == 1 && ups->load() == (fail_block ? 0u : 1u) && coordinator->retained() == 1 &&
            pending.size() == 1 && !pending[0].verified(), "result write failure retains its original BlockInput owner after viewer/listener destruction");
        fault->store(false);
        check(wait_for([&] { return coordinator->retained() == 0; }, std::chrono::seconds(7)) && downs->load() == 1 && ups->load() == 1 &&
            exact->load() && journal->sessions()[0].verified(),
            "original thread recovers exact result, releases only once, joins and verifies its object/scope in the background");
        coordinator.reset(); journal.reset();
    }
}

void durable_custom_block_requires_observer(const std::filesystem::path& dir) {
    for (const unsigned max_viewers : {1u, 2u}) {
        const auto root = dir / ("durable-block-custom-" + chast::random_token(16)); std::string error;
        if (!chast::harden_machine_state_directory(root.wstring(), &error)) { check(false, "custom block root protected"); continue; }
        std::shared_ptr<chast::ControlCleanupJournal> journal;
        std::shared_ptr<chast::ControlCleanupCoordinator> coordinator;
        auto control = std::make_shared<ControlState>(); auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, max_viewers, {}, {}, [&](auto& config) {
            host_test::use_media(config); config.settings.tunnel_id = "durable-block-custom-fixture";
            config.settings.keep_awake = false; config.settings.remove_wallpaper = false;
            config.cleanup_coordinator_factory = [&](const chast::ControlCleanupStoreIdentity& identity, std::string* failure) {
                journal = chast::ControlCleanupJournal::open(root.wstring(), identity, failure);
                if (journal) coordinator = std::make_shared<chast::ControlCleanupCoordinator>(journal);
                return coordinator;
            };
        });
        if (!host || !journal || !coordinator) { check(false, "custom block durable host starts"); continue; }
        chast::ServerInfo info; auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        if (viewer) {
            chast::HostControlResult result;
            check(viewer->request_host_action(chast::HostAction::BlockInput, true).ok() &&
                take_result(*viewer, chast::HostAction::BlockInput, result, std::chrono::seconds(5)) &&
                result.code == chast::HostActionCode::Failed && result.reason.find("durable observer") != std::string::npos,
                "durable host refuses a custom legacy BlockInput backend without invoking it");
            viewer->finish_client({}, std::chrono::seconds(1)); viewer.reset();
        } else check(false, "custom block refusal viewer connects");
        host->stop(); host.reset();
        check(control->count(chast::HostAction::BlockInput, true) == 0 && control->count(chast::HostAction::BlockInput, false) == 0 &&
            wait_for([&] { const auto states = journal->sessions(); return states.size() == 1 && states[0].verified(); }, std::chrono::seconds(5)),
            "unused original block factory retires without any legacy/native BlockInput API");
        coordinator.reset(); journal.reset();
    }
}

void failed_block_restoration(const std::filesystem::path& dir) {
    for (const uint32_t max_viewers : {1u, 2u})
    for (const bool persistent : {false, true}) {
        auto control = std::make_shared<ControlState>();
        auto clipboard = std::make_shared<ClipboardState>();
        if (!persistent || max_viewers == 1) clipboard->close();
        std::string error;
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, max_viewers);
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
            if (persistent) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                auto denied = connect_viewer(port, host->status().fingerprint, &info, &error);
                check(!denied && error.find("previous input cleanup is unresolved") != std::string::npos,
                      "pending BlockInput refuses a new desktop in both listener modes");
                if (denied) denied->finish_client({}, std::chrono::seconds(1));
                check(!host->resource_cleanup().empty(), "rejected admission preserves the old block obligation");
                auto file_viewer = connect_viewer(port, host->status().fingerprint, &info, &error,
                                                  chast::SessionMode::FileTransfer);
                check(file_viewer != nullptr, "pending BlockInput still permits a file-only connection");
                if (file_viewer) file_viewer->finish_client({}, std::chrono::seconds(1));
                control->fail_unblock = false;
                check(wait_for([&] {
                    const auto pending = host->resource_cleanup();
                    return std::none_of(pending.begin(), pending.end(),
                        [](const auto& entry) { return entry.block_input_pending; });
                }, std::chrono::seconds(8)),
                      "departed viewer's original block thread retries and confirms release");
                if (max_viewers == 2) check(!host->resource_cleanup().empty(),
                    "completed block recovery does not erase an unrelated blocked clipboard call");
                check(control->same_block_thread(), "block and all release attempts use the same owning thread");
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                auto recovered = connect_viewer(port, host->status().fingerprint, &info, &error);
                check(recovered != nullptr, "confirmed input release restores desktop admission");
                if (recovered) recovered->finish_client({}, std::chrono::seconds(1));
            }
        }
        clipboard->close();
        check(wait_for([&] { return host->resource_cleanup().empty(); }, std::chrono::seconds(8)),
              "released block and returned clipboard calls settle independently");
        host->stop();
        if (persistent) check(host->resource_cleanup().empty(),
                              "confirmed recovery leaves no pending block after listener stop");
    }
}

void live_block_release_retry(const std::filesystem::path& dir) {
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>();
    clipboard->close();
    std::string error;
    const auto port = free_udp_port();
    auto host = start_host(port, dir, control, clipboard, &error);
    check(host != nullptr, "live block retry host starts with a synthetic backend");
    if (!host) return;
    chast::ServerInfo info;
    auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
    check(viewer != nullptr, "live block retry viewer connects");
    if (viewer) {
        chast::HostControlResult result;
        check(viewer->request_host_action(chast::HostAction::BlockInput, true).ok() &&
            take_result(*viewer, chast::HostAction::BlockInput, result, std::chrono::seconds(5)) &&
            result.code == chast::HostActionCode::Ok && result.block_input,
            "live block starts before an explicit release failure");
        control->fail_next = true;
        check(viewer->request_host_action(chast::HostAction::BlockInput, false).ok() &&
            take_result(*viewer, chast::HostAction::BlockInput, result, std::chrono::seconds(5)) &&
            result.code == chast::HostActionCode::Failed && result.block_input,
            "failed explicit release keeps the active state");
        check(!host->resource_cleanup().empty(), "failed live release enters the connection cleanup ledger");
        check(take_result(*viewer, chast::HostAction::BlockInput, result, std::chrono::seconds(8)) &&
            !result.block_input && viewer->peer_alive(),
            "original-thread retry publishes the actual release to the live viewer");
        check(wait_for([&] { return !host->status().stats.block_input_active; }, std::chrono::seconds(3)),
            "live host statistics follow confirmed background release");
        check(viewer->request_host_action(chast::HostAction::BlockInput, true).ok() &&
            take_result(*viewer, chast::HostAction::BlockInput, result, std::chrono::seconds(5)) &&
            result.code == chast::HostActionCode::Ok && result.block_input &&
            control->count(chast::HostAction::BlockInput, true) == 2,
            "reblocking after automatic release calls the backend again");
        viewer->finish_client({}, std::chrono::seconds(1));
    }
    host->stop();
    check(host->resource_cleanup().empty(), "live retry and teardown leave no block obligation");
    check(control->same_block_thread(), "live toggle and retries retain the same thread owner");
}

void stopped_block_owner(const std::filesystem::path& dir) {
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
    std::string error;
    const auto port = free_udp_port();
    auto host = start_host(port, dir, control, clipboard, &error, 2);
    check(host != nullptr, "stopped listener block owner starts with a synthetic backend");
    if (!host) return;
    chast::ServerInfo info;
    auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
    if (viewer) {
        chast::HostControlResult result;
        check(viewer->request_host_action(chast::HostAction::BlockInput, true).ok() &&
            take_result(*viewer, chast::HostAction::BlockInput, result, std::chrono::seconds(5)) && result.block_input,
            "block active before stopping the listener");
        control->fail_unblock = true;
        viewer->finish_client({}, std::chrono::seconds(1));
    } else check(false, "stopped listener viewer connects");
    host->stop();
    check(!host->resource_cleanup().empty(), "listener stop preserves an unresolved block obligation");
    control->fail_unblock = false;
    check(wait_for([&] { return host->resource_cleanup().empty(); }, std::chrono::seconds(8)),
        "the original owner can finish release after the listener stopped");
    check(control->same_block_thread(), "stopped listener recovery still uses the original block thread");
}

void staged_clipboard_departure(const std::filesystem::path& dir) {
    for (const uint32_t max_viewers : {1u, 2u}) {
        struct Publication {
            std::mutex mutex;
            std::condition_variable wake;
            bool released = false, entered = false, existed_at_return = false;
            std::filesystem::path root, file;
        };
        auto publication = std::make_shared<Publication>();
        auto control = std::make_shared<ControlState>();
        auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
        std::string error;
        const auto port = free_udp_port();
        auto host = start_host(port, dir, control, clipboard, &error, max_viewers, {}, {}, [publication](auto& config) {
            config.clipboard_write_virtual_files = {};
            config.clipboard_write_files = [publication](const std::vector<std::string>& paths) {
                std::unique_lock lock(publication->mutex);
                if (paths.empty()) return false;
                const auto top = std::filesystem::path(std::u8string(paths.front().begin(), paths.front().end()));
                publication->root = top.parent_path().parent_path();
                publication->file = top / "published.bin";
                { std::ofstream output(publication->file); output << "staged data"; }
                publication->entered = true; publication->wake.notify_all();
                publication->wake.wait(lock, [&] { return publication->released; });
                publication->existed_at_return = std::filesystem::exists(publication->file);
                return true;
            };
        });
        check(host != nullptr, "staged clipboard host starts without changing the OS clipboard");
        if (!host) continue;
        chast::ServerInfo info;
        auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
        check(viewer != nullptr, "staging owner viewer connects");
        if (viewer) {
            chast::ClipboardContent list;
            list.seq = 1;
            list.formats.push_back({chast::ClipboardFormat::FileList,
                chast::encode_clipboard_file_list({{"empty", 0, {}, true}})});
            check(wait_for([&] { return host->status().stats.clipboard_sent > 0; }, std::chrono::seconds(5)),
                "host clipboard baseline is ready before the staged list");
            check(viewer->send_clipboard_content(std::move(list)).ok() && wait_for([&] {
                std::lock_guard lock(publication->mutex); return publication->entered;
            }, std::chrono::seconds(5)), "the real QUIC list reaches a blocked publication callback");
            const uint64_t old_id = host->viewers().empty() ? 0 : host->viewers().front().id;
            viewer->finish_client({}, std::chrono::seconds(1));
            check(wait_for([&] {
                const auto pending = host->resource_cleanup();
                return std::any_of(pending.begin(), pending.end(), [old_id](const auto& entry) {
                    return entry.connection_id == old_id && entry.clipboard_staging_pending;
                });
            }, std::chrono::seconds(5)), "departed connection retains its exact staging cleanup obligation");
            {
                std::lock_guard lock(publication->mutex);
                check(!publication->root.empty() && std::filesystem::exists(publication->file),
                    "staged bytes survive while the cancelled backend call is held");
            }
            auto next = connect_viewer(port, host->status().fingerprint, &info, &error);
            check(next != nullptr, "unrelated clipboard cleanup still permits the next desktop");
            {
                const auto pending = host->resource_cleanup();
                check(std::any_of(pending.begin(), pending.end(), [old_id](const auto& entry) {
                    return entry.connection_id == old_id && entry.clipboard_staging_pending;
                }), "replacement viewer cannot claim the previous staging directory's result");
            }
            host->stop();
            if (next) next->finish_client({}, std::chrono::seconds(1));
            check(!host->resource_cleanup().empty(), "listener stop preserves the held staging obligation");
        } else host->stop();
        {
            std::lock_guard lock(publication->mutex);
            publication->released = true; publication->wake.notify_all();
        }
        check(wait_for([&] { return host->resource_cleanup().empty(); }, std::chrono::seconds(8)),
            "staging and backend cleanup settle independently after listener stop");
        {
            std::lock_guard lock(publication->mutex);
            check(publication->existed_at_return && !std::filesystem::exists(publication->root),
                "publication finishes before the original staging directory actually disappears");
        }
    }
}

void published_staging_replacement(const std::filesystem::path& dir) {
    auto control = std::make_shared<ControlState>();
    auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
    struct Published { std::mutex mutex; std::filesystem::path root; };
    auto published = std::make_shared<Published>();
    std::string error;
    const auto port = free_udp_port();
    auto host = start_host(port, dir, control, clipboard, &error, 1, {}, {}, [published](auto& config) {
        config.clipboard_write_virtual_files = {};
        config.clipboard_write_files = [published](const std::vector<std::string>& paths) {
            if (paths.empty()) return false;
            const auto top = std::filesystem::path(std::u8string(paths.front().begin(), paths.front().end()));
            { std::ofstream output(top / "published.bin"); output << "clipboard data"; }
            std::lock_guard lock(published->mutex);
            published->root = top.parent_path().parent_path();
            return true;
        };
    });
    check(host != nullptr, "published staging host starts with a synthetic clipboard");
    if (!host) return;
    chast::ServerInfo info;
    auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error);
    check(viewer != nullptr, "published staging viewer connects");
    if (viewer) {
        auto publish = [&](uint64_t sequence) {
            chast::ClipboardContent list; list.seq = sequence;
            list.formats.push_back({chast::ClipboardFormat::FileList,
                chast::encode_clipboard_file_list({{"empty", 0, {}, true}})});
            return viewer->send_clipboard_content(std::move(list)).ok() && wait_for([&] {
                return host->status().stats.clipboard_received >= sequence;
            }, std::chrono::seconds(5));
        };
        check(publish(1), "successful publication is settled before clipboard revocation");
        std::filesystem::path original;
        { std::lock_guard lock(published->mutex); original = published->root; }
        host->set_permissions(chast::kPermissionAll & ~chast::kPermissionClipboard);
        check(!original.empty() && wait_for([&] { return !std::filesystem::exists(original); },
            std::chrono::seconds(8)) && viewer->peer_alive(),
            "revocation retires an already-published staging tree while the viewer stays online");
        host->set_permissions(chast::kPermissionAll);
        check(wait_for([&] { return (viewer->permissions() & chast::kPermissionClipboard) != 0; },
            std::chrono::seconds(5)), "clipboard permission can be restored after directory cleanup");
        check(publish(2), "a new list owns and publishes a new staging tree");
        std::filesystem::path second;
        { std::lock_guard lock(published->mutex); second = published->root; }
        chast::ClipboardContent text; text.seq = 3;
        text.formats.push_back({chast::ClipboardFormat::Text, {'n', 'e', 'w'}});
        check(viewer->send_clipboard_content(std::move(text)).ok() && !second.empty() && second != original &&
            wait_for([&] { return !std::filesystem::exists(second) &&
                host->status().stats.clipboard_received >= 3; }, std::chrono::seconds(8)),
            "a text replacement retires the previously published list's directory");
        viewer->finish_client({}, std::chrono::seconds(1));
    }
    host->stop();
    check(wait_for([&] { return host->resource_cleanup().empty(); }, std::chrono::seconds(5)),
        "published-list revocation and replacement settle their own cleanup obligations");
    const auto terminal = host->status().stats;
    check(terminal.clipboard_staging_cleanup_observed && terminal.clipboard_staging_cleanup.size() == 2 &&
        std::all_of(terminal.clipboard_staging_cleanup.begin(), terminal.clipboard_staging_cleanup.end(),
            [](const auto& result) { return result.complete(); }),
        "terminal session statistics retain both completed staging results");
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

void durable_source_flow(const std::filesystem::path& dir) {
    using namespace chast;
    for (unsigned max_viewers : {1u, 2u}) for (unsigned scenario : {0u, 1u, 2u}) {
        const bool supplied = scenario == 1, loss = scenario == 2;
        const auto root = dir / ("durable-source-" + random_token(16));
        const auto receive = root / "receive"; std::filesystem::create_directories(receive);
        const std::string content(8193, 'd'); const auto path = receive / "source.bin";
        { std::ofstream file(path, std::ios::binary); file << content; }
        const auto store = root / "journal"; std::string error;
        check(harden_machine_state_directory(store.wstring(), &error), "durable source test creates its own protected journal");
        std::shared_ptr<ControlCleanupJournal> journal; std::shared_ptr<ControlCleanupCoordinator> coordinator;
        auto control = std::make_shared<ControlState>(); auto clipboard = std::make_shared<ClipboardState>(); clipboard->close();
        auto opens = std::make_shared<std::atomic<unsigned>>(0), restores = std::make_shared<std::atomic<unsigned>>(0);
        auto reads = std::make_shared<std::atomic<unsigned>>(0), closes = std::make_shared<std::atomic<unsigned>>(0);
        auto failed = std::make_shared<std::atomic<bool>>(false), armed = std::make_shared<std::atomic<bool>>(loss);
        const auto port = free_udp_port();
        auto host = start_host(port, root, control, clipboard, &error, max_viewers, {}, {}, [&](auto& config) {
            host_test::use_media(config); config.settings.tunnel_id = "durable-source-host"; config.settings.allow_file_transfer = true;
            config.settings.keep_awake = false; config.settings.remove_wallpaper = false;
            config.cleanup_coordinator_factory = [&](const auto& identity, auto* e) {
                ControlCleanupJournalOptions options;
                options.write_checkpoint = [failed](auto point) { return !(failed->load() && point == ControlCleanupWritePoint::Written); };
                journal = ControlCleanupJournal::open(store.wstring(), identity, e, std::move(options));
                if (journal) coordinator = std::make_shared<ControlCleanupCoordinator>(journal); return coordinator;
            };
            config.observed_file_access_api = [supplied](const auto& i) -> std::optional<FileAccessResult> {
                if (!supplied || (i.api != FileAccessApi::Statistics && i.api != FileAccessApi::Revalidate)) return {};
                auto r = detail::query_original_access(i); r.identity.type = TokenImpersonation; r.identity.impersonation = SecurityImpersonation; return r;
            };
            config.observed_file_access_scope_api = [supplied, restores](const auto& i) -> std::optional<FileAccessScopeResult> {
                using A = FileAccessScopeApi; FileAccessScopeResult r; r.api = i.api; r.sequence = i.sequence; r.handle = i.handle; r.executed = 1;
                if (i.api == A::OpenPrevious) { r.errors[0] = ERROR_NO_TOKEN; return r; }
                if (i.api == A::TargetStatistics && supplied) {
                    r.executed = 0; r.query = detail::query_original_access({"", i.sequence, i.handle, FileAccessApi::Statistics, false});
                    r.query.identity.type = TokenImpersonation; r.query.identity.impersonation = SecurityImpersonation; return r;
                }
                if (i.api == A::SetTarget) { if (supplied) r.values[0] = 1; else { r.executed = 0; r.no_change = true; } return r; }
                if (i.api == A::Restore) { ++*restores; r.values[0] = 1; r.executed = 3; r.errors[1] = ERROR_NO_TOKEN; return r; }
                return {};
            };
            config.observed_file_source_api = [opens, reads, closes, failed, armed](const auto& i) -> std::optional<FileObjectResult> {
                if (i.api == FileObjectApi::Open) ++*opens;
                if (i.api == FileObjectApi::Close) ++*closes;
                if (i.api == FileObjectApi::Read) { ++*reads; if (armed->exchange(false)) failed->store(true); }
                return {};
            };
        });
        if (!host || !journal) { std::printf("     source host: %s\n", error.c_str()); check(false, "durable source host starts"); continue; }
        ServerInfo info; auto viewer = connect_viewer(port, host->status().fingerprint, &info, &error, SessionMode::FileTransfer);
        if (!viewer || !wait_for([&] { return host->status().connection_id != 0; }, std::chrono::seconds(5))) { check(false, "durable file viewer admits"); host->stop(); continue; }
        const auto id = host->status().connection_id;
        uint32_t transfer = 0;
        if (supplied) {
            HANDLE raw = nullptr; const bool queried = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw) != FALSE;
            std::shared_ptr<void> token; if (queried) token = {raw, [](void* h) { CloseHandle(h); }};
            check(queried && host->start_file_download(id, path.string(), &error, token), "operator preflight opens its durable source under the synthetic supplied-token scope");
        } else {
            FileDownloadResult result;
            check(viewer->request_file_download(101, "source.bin").ok() && wait_for([&] { return viewer->take_file_download_result(result); }, std::chrono::seconds(5)) && result.code == FileCode::Ok,
                "viewer request uses the original process-source path through the actual host"); transfer = result.transfer_id;
        }
        if (loss) {
            check(wait_for([&] { return host->status().stats.file_send_failures == 1; }, std::chrono::seconds(8)) && failed->load() && reads->load() == 1,
                "lost original native Read result makes the actual host fail hashing without publishing a source offer");
            FileOffer unexpected; check(!viewer->take_file_offer(unexpected), "a lost source acknowledgement never publishes a hash offer to the peer");
            check(!journal->sessions()[0].verified() && closes->load() == 0, "unconfirmed original source effect stays durable and its native Close is blocked");
            failed->store(false);
            check(wait_for([&] {
                const auto sessions = journal->sessions(); if (sessions.empty()) return false;
                return std::all_of(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& r) {
                    return r.kind != ControlCleanupResourceKind::FileSource || r.id < 64 || r.disposition == ControlCleanupDisposition::Verified;
                });
            }, std::chrono::seconds(8)) && reads->load() == 1 && closes->load() == 1,
                "the actual host reconciles its cached native Read and retires original source resources without replay while still connected");
            host->disconnect_viewer(id); viewer.reset(); host->stop(); host.reset();
            check(wait_for([&] { coordinator->retry(); return coordinator->retained() == 0; }, std::chrono::seconds(8)), "failed original transfer survives host destruction with complete durable cleanup");
            const auto settled = journal->sessions();
            check(settled.size() == 1 && settled[0].verified() && reads->load() == 1 && closes->load() == 1 &&
                std::all_of(settled[0].resources.begin(), settled[0].resources.end(), [](const auto& resource) {
                    return !resource.effect_pending && (resource.kind != ControlCleanupResourceKind::FileSource ||
                        resource.disposition == ControlCleanupDisposition::Verified);
                }), "lost native Read confirmation is reconciled once and the original CFO6 transaction ends durably");
            continue;
        }
        FileOffer offer;
        const bool offered = wait_for([&] { while (viewer->take_file_offer(offer)) if (!transfer || offer.transfer_id == transfer) return true; return false; }, std::chrono::seconds(8));
        if (offered) transfer = offer.transfer_id;
        std::array<uint8_t, 32> digest{}; sha256(reinterpret_cast<const uint8_t*>(content.data()), content.size(), digest);
        check(offered && offer.sha256 == digest && opens->load() == 1 && restores->load() == 1,
            "preflight/hash/offer retain one exact original source handle and one restored original access scope");
        if (!offered) { std::printf("     source offer: %s\n", host->status().download_error.c_str()); host->stop(); continue; }
        const uint64_t offset = 17;
        check(viewer->send_file_answer(transfer, FileCode::Ok, offset).ok(), "viewer resumes from its confirmed offset");
        std::string received; FileUploadState state;
        check(wait_for([&] {
            FileChunk chunk; while (viewer->receive_file_chunk(chunk, std::chrono::milliseconds(0)).ok())
                if (chunk.transfer_id == transfer) received.append(reinterpret_cast<const char*>(chunk.data.data()), chunk.data.size());
            return viewer->file_upload_state(transfer, state) && state.finished;
        }, std::chrono::seconds(8)) && state.error.empty() && received == content.substr(offset) && opens->load() == 1,
            "actual resumed QUIC bytes and FIN use the hashed original handle without reopening its path");
        check(viewer->send_file_result(transfer, FileCode::Ok, content.size()).ok() && wait_for([&] { return host->status().stats.files_sent == 1; }, std::chrono::seconds(5)),
            "the original transfer records the peer's successful result");
        check(wait_for([&] {
            const auto sessions = journal->sessions(); if (sessions.empty() || sessions[0].context.connection_id != id) return false;
            return std::all_of(sessions[0].resources.begin(), sessions[0].resources.end(), [](const auto& r) {
                return r.kind != ControlCleanupResourceKind::FileSource || r.id < 64 || r.disposition == ControlCleanupDisposition::Verified;
            });
        }, std::chrono::seconds(8)), "durable original worker/source/native/token proofs complete while the viewer connection remains active");
        check(host->disconnect_viewer(id) && wait_for([&] { return host->viewers().empty(); }, std::chrono::seconds(8)), "durable source viewer exits its actual native worker");
        viewer.reset(); host->stop(); host.reset();
        check(wait_for([&] { coordinator->retry(); return coordinator->retained() == 0; }, std::chrono::seconds(8)), "durable source cleanup remains verifiable after host destruction");
        bool source = false, file = false, quiescence = false;
        for (const auto& s : journal->sessions()) for (const auto& r : s.resources) {
            source |= r.retirement_evidence.size() >= 4 && std::equal(r.retirement_evidence.begin(), r.retirement_evidence.begin() + 4, "CSE1");
            file |= r.retirement_evidence.size() >= 4 && std::equal(r.retirement_evidence.begin(), r.retirement_evidence.begin() + 4, "CFE6");
            quiescence |= std::search(r.retirement_evidence.begin(), r.retirement_evidence.end(), "CSQ1", "CSQ1" + 4) != r.retirement_evidence.end();
        }
        check(source && file && quiescence && journal->sessions()[0].verified(), "actual host journal preserves source/native proofs and independent original-task quiescence");
        std::ifstream preserved(path, std::ios::binary); check(std::string(std::istreambuf_iterator<char>(preserved), {}) == content, "durable source cleanup preserves the operator's original file");
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::printf("FAIL WSAStartup\n");
        return 1;
    }
    const std::filesystem::path dir = temp_dir();
    std::string error;
    if (argc == 2 && std::string(argv[1]) == "--file-source") {
        file_source_cleanup_flow(dir); WSACleanup(); std::error_code ec; std::filesystem::remove_all(dir, ec); return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--durable-source") {
        durable_source_flow(dir); WSACleanup(); std::error_code ec; std::filesystem::remove_all(dir, ec); return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--durable-wallpaper") {
        durable_wallpaper_result_retry(dir); durable_wallpaper_shared_viewers(dir); durable_wallpaper_legacy_boundaries(dir);
        WSACleanup();
        std::error_code ignored; std::filesystem::remove_all(dir, ignored);
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--durable-admission") {
        durable_admission_flow(dir);
        durable_denied_handshake(dir);
        durable_input_result_retry(dir);
        durable_power_result_retry(dir);
        durable_custom_power_requires_observer(dir);
        durable_block_result_retry(dir);
        durable_custom_block_requires_observer(dir);
        WSACleanup();
        std::error_code ec; std::filesystem::remove_all(dir, ec);
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--durable-clipboard-tree") {
        durable_clipboard_tree_flow(dir);
        WSACleanup();
        std::error_code ec; std::filesystem::remove_all(dir, ec);
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--durable-clipboard-virtual") {
        durable_clipboard_virtual_flow(dir);
        WSACleanup();
        std::error_code ec; std::filesystem::remove_all(dir, ec);
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--durable-clipboard-ole") {
        bool unavailable = false;
        if (!initialize_private_clipboard_station(&error, &unavailable)) {
            std::printf("%s %s\n", unavailable ? "skip" : "FAIL", error.c_str());
            WSACleanup();
            return unavailable ? 77 : 1;
        }
        durable_clipboard_ole_flow(dir);
        OleSetClipboard(nullptr);
        OleUninitialize();
        WSACleanup();
        std::error_code ec; std::filesystem::remove_all(dir, ec);
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--durable-clipboard-staging") {
        bool unavailable = false;
        if (!initialize_private_clipboard_station(&error, &unavailable)) {
            std::printf("%s %s\n", unavailable ? "skip" : "FAIL", error.c_str());
            WSACleanup();
            return unavailable ? 77 : 1;
        }
        durable_clipboard_staging_flow(dir);
        OleSetClipboard(nullptr);
        OleUninitialize();
        WSACleanup();
        std::error_code ec; std::filesystem::remove_all(dir, ec);
        return failures ? 1 : 0;
    }
    const uint16_t port = free_udp_port();
    check(port != 0, "a loopback port is available");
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
    live_block_release_retry(dir);
    stopped_block_owner(dir);
    staged_clipboard_departure(dir);
    published_staging_replacement(dir);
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
