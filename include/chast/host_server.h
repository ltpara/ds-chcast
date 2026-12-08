#pragma once

// The host half of a chast session: listener, capture, encode and the
// per-session handshake, packaged so the command-line tool and the tray
// application run the same code.
//
// One HostServer owns one listener. With max_viewers == 1 it serves viewers in
// sequence; above 1 the listener hands every accepted connection to a
// per-viewer HostServer worker, so a slow, stalled or vanishing viewer cannot
// hold up the others. Each viewer gets its own handshake, approval,
// permissions, streams and audit record. Desktop capture/encoding are shared
// per display; system audio, policy, listener, certificate and carrier are
// shared. Only one desktop viewer at a time holds the control lease, so input injection and the
// host-wide privacy overlay have a single owner.
//
// A viewer picks a display in Hello; the capturer and encoder are created after
// the handshake so the announcement describes the output that is actually read.
// When the viewer leaves, its connection is closed and the listener stays up
// for the next one. In one-time token mode the token is rotated once the last
// active viewer has gone.
//
// status() may be read from any thread. A multi-viewer host reports the
// focused (most recently admitted) viewer and the live viewer count; the
// legacy operator actions below target that focused viewer. Operator UIs use
// connection IDs so admission or departure cannot silently retarget an action.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>
#include <string>
#include <thread>
#include <vector>

#include "chast/carrier.h"
#include "chast/capture.h"
#include "chast/display_mode.h"
#include "chast/display_cleanup.h"
#include "chast/display_privacy.h"
#include "chast/virtual_display.h"
#include "chast/wallpaper.h"
#include "chast/block_input.h"
#include "chast/camera.h"
#include "chast/clipboard.h"
#include "chast/clipboard_worker.h"
#include "chast/clipboard_channel.h"
#include "chast/encoder.h"
#include "chast/elevation.h"
#include "chast/file_transfer.h"
#include "chast/host_security.h"
#include "chast/power_request.h"
#include "chast/desktop.h"
#include "chast/host_settings.h"
#include "chast/input.h"
#include "chast/media_cleanup.h"
#include "chast/protocol.h"
#include "chast/quic.h"
#include "chast/control_cleanup_admission.h"
#include "chast/control_cleanup_receipt.h"

namespace chast {

struct DurableClipboardFileTreeState;
class ControlCleanupFileTree;

class AudioReference;
class IAudioDecoder;
class IAudioPlayer;
class ILoopbackCapture;
class IMicrophoneCapture;
class WallpaperRemoval;
struct AudioPlayerConfig;
struct MicrophoneCaptureConfig;
struct ViewerRegistry;
struct HostCleanupLedger;
class SharedWallpaper;
class FileSendCleanup;
struct FileSendAccess;
class BlockInputOwner;
class ClipboardStaging;
class ControlCleanupCoordinator;
struct ControlCleanupStoreIdentity;

// Outstanding backend calls or failed local-input restoration, retained after
// a viewer worker departs. An empty list is not an all-resource receipt.
struct HostResourceCleanup {
    uint64_t connection_id = 0;
    std::string subject;
    std::array<uint8_t, 32> control_role_revision{};
    bool clipboard_pending = false;
    bool block_input_pending = false;
    bool input_pending = false;
    InputCleanupStatus input;
    bool transport_pending = false;
    QuicTransportCleanupStatus transport;
    bool clipboard_files_pending = false;
    bool clipboard_staging_pending = false;
    std::vector<FileCleanupStatus> clipboard_staging;
    bool media_pending = false;
    std::vector<MediaCleanupStatus> media;
    bool elevation_pending = false;
    std::vector<ElevationCleanupStatus> elevation;
    bool wallpaper_pending = false;
    std::vector<WallpaperCleanupStatus> wallpaper;
    bool display_pending = false;
    std::vector<DisplayCleanupStatus> displays;
    bool file_receive_pending = false;
    std::vector<FileCleanupStatus> file_receivers;
    bool file_source_pending = false;
    std::vector<FileCleanupStatus> file_sources;
};

enum class HostState {
    Stopped,    // not started, or the run ended
    Listening,  // bound and waiting for a viewer
    Streaming,  // a viewer is connected and frames are flowing
    Failed,     // the run stopped on an error; status().error says why
};

struct HostServerStats {
    uint64_t sessions = 0;  // viewers that passed the handshake
    uint64_t frames = 0;
    uint64_t encoded = 0;
    uint64_t keyframes = 0;
    uint64_t bytes = 0;
    uint64_t pointer_only = 0;
    uint64_t repeats = 0;
    uint64_t send_errors = 0;
    uint64_t stream_updates = 0;
    // Adaptive bitrate and link telemetry. target_bitrate starts at the
    // configured bitrate minus the audio reserve and only moves when the
    // controller sees loss, RTT inflation or a filling send queue.
    // framerate is the capture rate the ladder picked for that target, and
    // resolution_percent is the encoded picture size as a percentage of the
    // captured frame (100, 75 or 50).
    uint32_t target_bitrate = 0;  // bits per second
    // Lowest target a rate decision applied this session, so a verification
    // run can tell a link that forced a cut from one that never reacted.
    uint32_t lowest_target_bitrate = 0;  // bits per second
    uint16_t framerate = 0;
    uint16_t resolution_percent = 100;
    uint64_t abr_changes = 0;
    uint64_t resolution_changes = 0;
    // Viewer-requested display switches handled this session: completed
    // rebuilds plus no-ops (the requested output was already streaming), and
    // refused requests (not found, busy or the rebuild failed).
    uint64_t display_switches = 0;
    uint64_t display_switch_failures = 0;
    // Viewer-requested display mode changes for the streamed output: answered
    // Ok (a completed change or the mode was already running) and refused.
    uint64_t display_mode_changes = 0;
    uint64_t display_mode_failures = 0;
    double rtt_ms = 0.0;
    double min_rtt_ms = 0.0;
    double application_rtt_ms = 0.0;
    uint64_t qos_probe_replies = 0;
    double video_delivery_ms = 0.0;
    double video_pending_ms = 0.0;
    uint64_t video_receipts = 0;
    uint64_t video_pending_frames = 0;
    // Local post-encode queue waiting on the most recently delivered stream,
    // its session maximum, and dependency chains discarded for age. These
    // exclude transport/decoder/presentation and source-thread dispatch.
    uint64_t video_queue_wait_ms = 0;
    uint64_t video_max_queue_wait_ms = 0;
    uint64_t video_expired_frames = 0;
    uint64_t video_age_resyncs = 0;
    // Resyncs this subscriber suppressed because it was still inside its
    // keyframe backoff. A high count means a viewer that keeps asking for
    // keyframes instead of draining what it already has.
    uint64_t video_resync_backoffs = 0;
    VideoIdrSendStats video_idr_send;
    double send_kbps = 0.0;  // encoded payload rate over the last ABR interval
    bool client_connected = false;  // at least one viewer got through
    bool peer_left = false;         // the last session ended with the peer gone
    bool stats_received = false;
    ClientStats peer;
    InputStats input_stats;
    InputCleanupStatus input_cleanup;
    QuicTransportCleanupStatus transport_cleanup;
    std::vector<MediaCleanupStatus> media_cleanup;
    bool media_cleanup_observed = false;
    bool elevation_cleanup_observed = false;
    std::vector<ElevationCleanupStatus> elevation_cleanup;
    bool wallpaper_cleanup_observed = false;
    std::vector<WallpaperCleanupStatus> wallpaper_cleanup;
    bool display_cleanup_observed = false;
    std::vector<DisplayCleanupStatus> display_cleanup;
    bool file_receive_cleanup_observed = false;
    std::vector<FileCleanupStatus> file_receive_cleanup;
    bool file_source_cleanup_observed = false;
    std::vector<FileCleanupStatus> file_source_cleanup;
    bool clipboard_staging_cleanup_observed = false;
    std::vector<FileCleanupStatus> clipboard_staging_cleanup;
    uint64_t input_events = 0;
    uint64_t input_releases = 0;
    // Clipboard updates applied locally (received from the viewer) and sent
    // out (local changes). Both stay zero when clipboard sync is disabled.
    uint64_t clipboard_sent = 0;
    uint64_t clipboard_received = 0;
    // Viewer items the local clipboard refused; the previous content stays.
    uint64_t clipboard_write_failures = 0;
    // Chat lines sent to the viewer and received from it. Both directions are
    // ungated by permissions; an admitted session is the authorization.
    uint64_t chat_sent = 0;
    uint64_t chat_received = 0;
    // Composed text blocks accepted from the viewer for Unicode injection
    // (protocol v36). Gated by the input permission like InputEvent.
    uint64_t text_received = 0;
    // Viewer uploads that were verified and renamed into place, their total
    // size, and offers that were refused or failed before that.
    uint64_t files_received = 0;
    uint64_t file_bytes_received = 0;
    uint64_t file_failures = 0;
    // Operator downloads the viewer accepted and verified, their total size,
    // attempts that failed before the viewer confirmed the digest, and
    // downloads the viewer stopped itself. A cancel is not a send failure: it
    // is counted apart so the operator can tell “the viewer cancelled” from
    // “the host could not send”.
    uint64_t files_sent = 0;
    uint64_t file_bytes_sent = 0;
    uint64_t file_send_failures = 0;
    uint64_t file_send_cancels = 0;
    // System sound. audio_active says whether the current session announced
    // and is still sending audio; the counters cover packets handed to the
    // transport, encoded bytes, packets dropped by the capture or send queues,
    // and failures that turned audio off.
    bool audio_active = false;
    uint64_t audio_packets = 0;
    uint64_t audio_bytes = 0;
    uint64_t audio_dropped = 0;
    uint64_t audio_capture_dropped = 0;
    uint64_t audio_send_dropped = 0;
    uint64_t audio_stale_dropped = 0;  // discarded by the shared queue age budget
    uint64_t audio_max_submit_gap_ms = 0;  // gap between packets handed to QUIC
    uint64_t audio_max_capture_age_ms = 0; // oldest capture-to-submit delay
    uint64_t audio_datagrams_framed = 0;
    uint64_t audio_datagram_submit_to_framed_us = 0;
    uint64_t audio_datagram_max_submit_to_framed_us = 0;
    uint64_t audio_datagram_submit_to_framed_over_100ms = 0;
    size_t audio_datagrams_pending = 0;
    uint64_t audio_errors = 0;
    uint64_t audio_capture_recoveries = 0;
    uint64_t audio_gate_transitions = 0;
    // Host-control actions (protocol v38): restart, console lock and local
    // input blocking. `block_input_active` is the state this session set; the
    // host always releases it when the session ends or the permission is
    // revoked.
    uint64_t host_actions = 0;
    uint64_t host_action_failures = 0;
    bool block_input_active = false;
    uint64_t block_input_release_failures = 0;
    // Sessions the host closed itself after the configured idle timeout ran
    // out. Zero while auto-disconnect is off or the viewer keeps interacting.
    uint64_t idle_disconnects = 0;
    // OS login (protocol v39): passwords typed at the host's logon or lock
    // screen. `os_login_requests` counts every request, `os_login_failures`
    // the ones not answered Ok. The password itself is never kept here.
    uint64_t os_login_requests = 0;
    uint64_t os_login_failures = 0;
    // Session select (protocol v40): list and select requests handled, and the
    // accepted handoffs. A selection of the current session is answered Ok
    // without counting as a switch.
    uint64_t session_list_requests = 0;
    uint64_t session_select_requests = 0;
    uint64_t session_switches = 0;
    uint64_t session_select_failures = 0;
    // Remote configuration (protocol v46): requests read or changed, and the
    // ones refused. A query (mask 0) counts as a request.
    uint64_t remote_config_requests = 0;
    uint64_t remote_config_failures = 0;
    // Near-end frames that passed through echo cancellation and how many times
    // its adaptive filter restarted (playback start/stop or endpoint reopen).
    uint64_t audio_dsp_frames = 0;
    uint64_t audio_dsp_resets = 0;
    uint64_t audio_reference_underruns = 0;
    bool audio_dsp_requested = false;
    bool audio_dsp_active = false;
    std::string audio_dsp_error;
    bool audio_recovering = false;
    // Privacy mode: whether the local screen is masked right now, and how many
    // viewer requests changed it (refusals included).
    bool privacy_mode_active = false;
    uint64_t privacy_mode_changes = 0;
    // Ctrl+Alt+Del requests and how many were refused or failed. Every request
    // is answered, so a failed one never ends the session.
    uint64_t sas_requests = 0;
    uint64_t sas_failures = 0;
    // Viewer stream preferences: every request handled, the ones that changed
    // the encoder or its rate, and the refusals (unsupported codec, failed
    // rebuild or a busy cooldown). A request that already matched the stream
    // is counted only in requests.
    uint64_t stream_option_requests = 0;
    uint64_t stream_option_changes = 0;
    uint64_t stream_option_failures = 0;
    // Viewer microphone. microphone_active says whether the viewer currently
    // has a CMIC stream open; the counters cover decoded blocks played on the
    // host, packets and bytes that failed to decode, and the player's
    // underruns (a gap the queue could not cover).
    bool microphone_active = false;
    uint64_t microphone_packets = 0;
    uint64_t microphone_bytes = 0;
    uint64_t microphone_frames = 0;
    uint64_t microphone_errors = 0;
    uint64_t microphone_underruns = 0;
    // Streams opened over the session, including reconnects after the viewer
    // toggled the microphone off and on.
    uint64_t microphone_streams = 0;
    // Voice call (protocol v37): the host microphone uplink the viewer asked
    // for. requests counts every start request seen, accepted the calls that
    // answered Ok, completed the calls that stopped for any reason after being
    // accepted, and packets/bytes the Opus packets handed to the transport.
    bool voice_call_active = false;
    uint64_t voice_call_requests = 0;
    uint64_t voice_call_accepted = 0;
    uint64_t voice_call_completed = 0;
    uint64_t voice_call_packets = 0;
    uint64_t voice_call_bytes = 0;
    uint64_t voice_call_dropped = 0;
    uint64_t voice_call_stale_dropped = 0;
    uint64_t voice_call_errors = 0;
    uint64_t voice_dsp_frames = 0;
    uint64_t voice_dsp_resets = 0;
    uint64_t voice_reference_underruns = 0;
    bool voice_dsp_requested = false;
    bool voice_dsp_active = false;
    std::string voice_dsp_error;
    // Pointer traffic. cursor_sent counts the CursorUpdates handed to the
    // transport; cursor_shapes is how many of them carried a sprite and
    // cursor_bytes their total sprite size. cursor_dropped counts updates the
    // full control queue refused (the next frame sends the same state again).
    uint64_t cursor_sent = 0;
    uint64_t cursor_shapes = 0;
    uint64_t cursor_bytes = 0;
    uint64_t cursor_dropped = 0;
    uint64_t cursor_errors = 0;
};

struct HostStatus {
    HostState state = HostState::Stopped;
    uint64_t connection_id = 0; // Process-local, never reused; zero outside a live session.
    SessionMode session_mode = SessionMode::Desktop;
    PermissionMask approved_permissions = 0;
    // Viewers admitted right now. Above one, the fields below describe the
    // focused viewer (the most recently admitted) and stats.sessions counts
    // every viewer this host has admitted.
    size_t active_viewers = 0;
    // Failed restores from active or departed viewers. Nonzero after stop
    // means shutdown could not restore every temporary mode within its budget.
    size_t display_mode_recoveries_pending = 0;
    std::string display_mode_recovery_error;
    DisplayRecoveryState display_recovery;
    std::string fingerprint;  // SHA-256 of the certificate this host presents
    std::string token;        // the token CLI/automation has to send
    // The live authentication policy. The tray shows the temporary password
    // and the security page reads the rest; a running server reflects edits
    // only after it is recreated, except for the temporary password.
    HostAuthMode auth_mode = HostAuthMode::Both;
    bool password_configured = false;
    bool two_factor_enabled = false;
    std::string temporary_password;  // empty in click and service modes
    // Permissions granted to the current (or last) viewer after approval and
    // any live reduction. 0 when no viewer was admitted yet.
    PermissionMask session_permissions = 0;
    std::string peer_address;  // "ip:port" of the current or last viewer
    std::string session_id;
    uint16_t requested_display = kDisplayAuto;
    size_t display_index = 0;
    std::string display_name;
    // True when the stream is the merged union of every display on the
    // compositor's adapter. display_index is 0 and display_name is a synthetic
    // label in that case; stream.displays lists the members.
    bool display_merged = false;
    // The operator's most recent download to the viewer. `download_active`
    // stays true while the offer is pending or bytes are flowing; the tray
    // shows the name and progress while it does.
    bool download_active = false;
    std::string download_name;
    uint64_t download_size = 0;
    uint64_t download_sent = 0;
    std::string download_error;
    // TCP/WebSocket fallback. carrier_port is QUIC port + 1 and
    // carrier_error stays empty while it is healthy; a failed bind leaves the
    // host serving QUIC only. The counters are refreshed by status().
    bool carrier_listening = false;
    uint16_t carrier_port = 0;
    std::string carrier_error;
    uint64_t carrier_connections = 0;
    uint64_t carrier_active = 0;
    ServerInfo stream;  // description from the last announce
    HostServerStats stats;
    std::string error;  // empty unless the run stopped on a failure
};

struct HostViewer {
    uint64_t id = 0;
    std::string session_id;
    std::string peer_address;
    SessionMode mode = SessionMode::Desktop;
    PermissionMask permissions = 0;
    PermissionMask approved_permissions = 0;
    bool controls_input = false;
    bool disconnecting = false;
};

// The live, permission-checked connection that asked for elevation. A local
// approval/lifecycle provider must revalidate this identity before creating a
// capability; remote request IDs are included only for response correlation.
struct ElevationRequestContext {
    uint64_t connection_id = 0;
    uint32_t request_id = 0;
    std::string peer_address;
    SessionMode mode = SessionMode::Desktop;
    PermissionMask permissions = 0;
    // A portable helper currently captures one primary display and encodes
    // CPU BGRA through software VP9. Other elevation providers may ignore this.
    bool helper_capture_supported = false;
    std::string helper_capture_unavailable_reason;
};

struct HostServerConfig {
    HostSettings settings;
    // Trusted producer/broker owns this factory. It receives the actual host
    // certificate and OS owner; never accepts a viewer/policy-selected root.
    std::function<std::shared_ptr<ControlCleanupCoordinator>(const ControlCleanupStoreIdentity&, std::string*)>
        cleanup_coordinator_factory;
    // Optional trusted recovery participant. The actual admitted connection
    // is supplied by the host; only a sealed, separately authorized owner is
    // accepted. A configured rejection never falls back to path-only resume.
    // This does not bypass old obligations in the admission coordinator.
    std::function<std::shared_ptr<IResumedFileReceive>(const ControlCleanupContext&, const FileReceiveOptions&, bool clipboard, std::string*)>
        file_receive_resume_factory;
    // Held only after admission and released on every session exit. Tests
    // can observe ownership without changing the machine's power behavior.
    std::function<std::unique_ptr<ISessionPowerRequest>(bool, std::string*)>
        power_request_factory = create_session_power_request;
    std::function<std::shared_ptr<ISessionPowerRequest>(bool, std::string*, PowerRequestObserver)>
        observed_power_request_factory;
    // Explicit synthetic/native boundary. A custom legacy host_control
    // callback is never silently replaced with real BlockInput in durable mode.
    BlockInputApiProvider observed_block_input_api;
    // File-source tests query/duplicate only their own handles and synthesize
    // original-thread SetTarget/Restore. Production leaves these unset.
    FileAccessApiProvider observed_file_access_api;
    FileAccessScopeApiProvider observed_file_access_scope_api;
    FileObjectApiProvider observed_file_source_api;
    // Injectable platform boundaries for deterministic host integration tests.
    // Defaults prefer DXGI capture and fall back to GDI while retaining GPU
    // conversion and hardware encoding.
    std::function<std::vector<DisplayInfo>()> displays = enumerate_displays;
    // Empty selects the Win32 mode backend. Shared with worker configurations.
    std::shared_ptr<IDisplayModeBackend> display_modes;
    std::function<std::unique_ptr<DisplayPrivacyBackend>(const std::string&, const std::wstring&)>
        display_privacy_factory = make_display_privacy_backend;
    std::function<std::unique_ptr<DisplayPrivacyBackend>(const std::wstring&)>
        display_management_factory = make_display_management_backend;
    std::function<bool(std::vector<VirtualDisplayOutput>&, std::string*)>
        display_outputs = enumerate_virtual_display_outputs;
    std::function<std::wstring(const std::wstring&)> display_device = virtual_display_device_name;
    std::function<VirtualDisplayStatus()> virtual_display_status = [] {
        return classify_virtual_display_probe(probe_virtual_display());
    };
    std::function<std::unique_ptr<IDxgiCapturer>(const DisplayInfo&, const CaptureConfig&,
                                               std::string*)> capture_factory =
        [](const DisplayInfo& display, const CaptureConfig& config, std::string* error) {
            return create_shared_capturer(display, config, error);
        };
    std::function<std::unique_ptr<IVideoEncoder>(ID3D11Device*, const EncoderConfig&,
                                                std::string*)> encoder_factory = create_encoder;
    std::function<std::vector<CameraDevice>()> cameras = enumerate_cameras;
    std::function<std::unique_ptr<IDxgiCapturer>(const CameraDevice&, LUID, uint32_t,
                                               std::string*)> camera_capture_factory = create_camera_capturer;
    std::function<InputDesktopStatus()> desktop_status = input_desktop_status;
    std::function<bool(std::string*, bool*)> follow_desktop = follow_input_desktop;
    // Called on a dedicated pointer thread; custom media backends can inject
    // their own sampler without sharing capture/encoder thread state.
    std::function<bool(const DisplayInfo&, CursorInfo&)> cursor_sampler =
        [](const DisplayInfo& display, CursorInfo& cursor) {
            std::string error;
            return follow_input_desktop(&error) && sample_desktop_cursor(display, cursor);
        };
    // The tray keeps its identity in the user's store; the Windows service
    // worker uses the machine store so the fingerprint survives logins.
    IdentityScope identity_scope = IdentityScope::CurrentUser;
    std::shared_ptr<void> identity_user_token;
    std::string expected_identity_fingerprint;
    std::function<ElevationState()> elevation_state;
    std::function<std::shared_ptr<IElevationTask>(const ElevationRequestContext&)>
        request_elevation;
    // Portable helper mode uses a per-viewer elevated capture task instead of
    // the legacy whole-host UAC handoff. It also gates requests whose selected
    // display/decoder cannot be represented by the helper worker.
    bool portable_helper_mode = false;
    // Machine worker: no temporary password. By default it requires a
    // permanent password; service_approval can enable an operator channel.
    bool service_mode = false;
    // Enables Click/Both only when the worker supplies an authenticated local
    // approval channel. A missing operator must refuse, never auto-approve.
    bool service_approval = false;
    // Walk the injection path without calling SendInput. Only for tests.
    bool dry_run_input = false;
    // Optional dry-run evidence hooks for isolated native acceptance tests.
    // Production callers leave these unset.
    std::function<void(const INPUT&)> dry_run_input_observer;
    std::function<void(const char*)> input_release_trace;
    DryRunInputApiResultProvider dry_run_input_api_result_provider;
    DryRunInputDesktopProvider dry_run_input_desktop_provider;
    bool want_hdr = true;
    bool capture_cursor = true;
    CaptureBackend capture_backend = CaptureBackend::Auto;
    // Loopback silence gate: after this much digital silence the encoder stops
    // receiving samples. Zero encodes silence too, keeping the receiver's
    // playout fed so starvation measurements are not confused with host gating.
    uint32_t audio_silence_gate_ms = 2000;
    // Which hardware encoder family to use. Auto keeps oneVPL first and falls
    // back to FFmpeg's nvenc/amf/qsv; the command line can pin one for tests.
    EncoderBackend encoder_backend = EncoderBackend::Auto;
    // End the run after the first session, however it ends. The command-line
    // server uses this; the tray keeps listening.
    bool serve_once = false;
    // Stop this many seconds after the first stream was announced; 0 = run
    // until stop().
    double run_seconds = 0.0;
    // Re-announce the stream once, two seconds in. Exercises the viewer's
    // update path; the loopback check turns it on.
    bool reannounce = false;
    // Scale the encoded picture once, 2.5 s in, through the adaptive-
    // resolution path (including the encoder recreation and the second IDR).
    // Exercises a live resize for the loopback check; 0 leaves it off.
    uint16_t resolution_probe_percent = 0;
    // Force an IDR this often; 0 leaves key frames to viewer requests.
    uint32_t keyframe_interval_ms = 0;
    // Let the host lower the encoder bitrate and frame rate when the transport
    // reports loss, RTT inflation or a full send queue. The configured bitrate
    // (less the audio reserve) is the ceiling; the target recovers when the
    // path is clean again.
    bool adaptive_bitrate = true;
    // Keep the configured frame rate even though ABR may be off. Probes that
    // assert exact rates turn this off; RustDesk's enable-abr only gates the
    // quality ratio, so FPS adaptation stays on in production.
    bool adaptive_fps = true;
    // How long the first wait_for_client() may take; 0 = wait forever. Later
    // waits are unlimited.
    uint32_t first_client_timeout_ms = 0;
    uint32_t finish_timeout_ms = 15000;
    // Test hook: overrides settings.auto_disconnect_minutes when non-zero.
    // A loopback check cannot wait whole minutes, and the session logic must
    // still be the same one a configured host runs.
    uint32_t auto_disconnect_ms = 0;
    // Consecutive open/session failures before the run gives up. 0 retries
    // forever: the service worker must survive a locked desktop, where
    // capture fails until the user unlocks.
    uint32_t max_consecutive_failures = 5;

    // Human-readable progress, one line per event. May be empty.
    std::function<void(const std::string&)> log;
    // Opt-in diagnostic sampling; no media contents or credentials are logged.
    bool media_timing_trace = false;
    // Asked when the security policy wants the operator to decide. Returning
    // allow=false refuses the viewer and keeps listening. `request.permissions`
    // is the ceiling approval starts from; the returned mask may only reduce
    // it. Runs on the host thread while the viewer waits.
    std::function<ClientApproval(const ClientRequest&)> approve_client;
    // Called when the initial token is generated or a spent one is replaced.
    // The tray saves it so the next connection uses the shown token.
    std::function<void(const std::string&)> token_changed;
    // The trust list changed: a viewer asked to be remembered, a trusted
    // device reconnected, or the operator revoked one. Called on the host
    // thread; the receiver saves the list so it survives a restart.
    std::function<void(const std::vector<TrustedDevice>&)> trusted_devices_changed;
    // A successful password login replaced an older PBKDF2 hash with one at
    // the current cost. Called on the host thread; the receiver saves the new
    // encoding so the upgrade survives a restart.
    std::function<void(const std::string&)> password_hash_changed;
    // A viewer changed persistent host settings through RemoteConfigRequest.
    // Called on the host thread after the change was applied to this
    // session's copy; the receiver stores the exposed switches so they
    // survive a restart. Only the remote-config fields differ from the
    // listener's copy.
    std::function<void(const HostSettings&)> settings_changed;
    // Called after HelloAck with the description that went out.
    std::function<void(const ServerInfo&)> stream_announced;
    // Called for every encoded access unit that was handed to the transport,
    // in wire order. `data` is only valid for the duration of the call.
    std::function<void(const FrameHeader&, const uint8_t* data, size_t size)> packet;
    // Called for every InputEvent the session drained, in order.
    std::function<void(const InputEvent&)> input_event;
    // Rich clipboard access. Empty means the real Win32 backend (text, HTML,
    // RTF and DIB); the loopback check substitutes an in-memory pair so it
    // never touches the operator's clipboard. Reads run on a background
    // thread together with writes. Callbacks must own captured state because
    // an in-flight OS call can finish after stop() and destruction.
    // Legacy bool sources: true with empty output means Empty; false Failed.
    std::function<bool(ClipboardContent&)> clipboard_read;
    std::function<bool(const ClipboardContent&)> clipboard_write;
    // CF_HDROP access. Empty reads the real clipboard; the loopback check
    // substitutes a list so it never touches the operator's clipboard.
    // This legacy test hook returns false for no file list; the real backend
    // distinguishes failed access from an observed empty list.
    std::function<bool(std::vector<std::string>&)> clipboard_read_files;
    // Optional legacy staged-file sink for integrations that need CF_HDROP
    // paths. With neither hook set, native Windows publishes virtual files.
    std::function<bool(const std::vector<std::string>&)> clipboard_write_files;
    // Receives an offer without reading it. Takes precedence over the legacy
    // sink; callbacks retain shared state if their paste target uses it later.
    std::function<bool(std::shared_ptr<ClipboardVirtualFiles>)> clipboard_write_virtual_files;
    // Called on the host thread for every ChatMessage the viewer sent. The
    // operator UI appends it to the chat window; the message is not echoed.
    std::function<void(const std::string&)> chat_message;
    // Identifies the sender even while other viewers join or leave.
    std::function<void(uint64_t, const std::string&)> viewer_chat_message;
    // Called on the host thread for every composed text block the injector
    // accepted (protocol v36). The text has already been queued for Unicode
    // injection; the hook is for diagnostics and the loopback check.
    std::function<void(const std::string&)> text_input;
    // Called after an upload passed its digest and was renamed into place.
    std::function<void(const std::string& path, uint64_t bytes)> file_received;
    // Creates the system-audio source. Empty opens the default render
    // endpoint's loopback; the loopback check substitutes a synthetic tone so
    // it covers encode -> wire -> decode without a sound card. Called only
    // when settings.allow_audio is set; returning nullptr (with `error`) means
    // this session streams video only.
    std::function<std::unique_ptr<ILoopbackCapture>(std::string*)> audio_capture;
    // Creates the microphone player. Empty opens the default render endpoint;
    // the loopback check substitutes a sink that only counts frames so it does
    // not make noise. The config carries the render sink that feeds the host
    // AEC references; a substitute must call it for accepted playback. Created
    // lazily, the first time a viewer opens CMIC.
    std::function<std::unique_ptr<IAudioPlayer>(const AudioPlayerConfig&, std::string*)>
        microphone_player;
    // Creates the host microphone a viewer's voice call sends (protocol v37).
    // The config carries settings.voice_microphone as device_id; empty follows
    // the default communications capture device. The loopback check
    // substitutes a synthetic packet source and inspects the requested
    // device and DSP options. Called only while settings.allow_microphone is set; returning
    // nullptr (with `error`) answers the call with Failed.
    std::function<std::unique_ptr<IMicrophoneCapture>(const MicrophoneCaptureConfig&,
                                                      std::string*)>
        voice_capture;
    // Removes the desktop wallpaper for the authorized session, restoring it
    // when the session ends or the host restarts. Empty uses the Win32
    // backend; the loopback check substitutes a no-op so a test never changes
    // the operator's desktop. Only called while settings.remove_wallpaper is
    // set.
    std::function<std::unique_ptr<WallpaperRemoval>(std::string*)> wallpaper_remover;
    // A custom legacy wallpaper factory cannot supply durable ownership.
    // Synthetic providers must be explicit; an empty provider uses native SPI.
    std::function<std::shared_ptr<IObservedWallpaperRemoval>(WallpaperObserver, std::string*)> observed_wallpaper_factory;
    WallpaperApiProvider observed_wallpaper_api;
    // Injects Ctrl+Alt+Del. Empty uses the platform SendSAS in service mode and
    // answers Unsupported otherwise (the tray host cannot call it). The
    // loopback check substitutes a callback so it never touches the real
    // secure desktop; returning false fills the reason and reports Failed.
    std::function<bool(std::string*)> send_sas;
    // Performs one host-control action: restart, console lock, or block/unblock
    // the local keyboard and pointer. Empty uses the Win32 backend. The
    // loopback check substitutes callbacks so a test never reboots or blocks
    // the operator's input; returning false fills the reason and reports
    // Failed. Block/unblock runs on a dedicated owning thread, which can keep
    // retrying after the viewer departs; callbacks must own captured state.
    std::function<bool(HostAction action, bool block_input, std::string*)> host_control;
    // Reads what the host can type an OS password into. Empty uses the Win32
    // backend, which reports Unavailable when this process cannot open the
    // secure desktop (the tray application) and Unlocked unless a sign-in or
    // lock screen is actually current.
    std::function<OsLoginStatus()> os_login_state;
    // Types the OS password and Return. Empty uses the session's input
    // injector. Returning false fills the reason and reports Failed. The
    // password must never be logged or written anywhere by this callback.
    std::function<bool(const std::string& password, std::string*)> os_login;
    // Enumerates the Windows sessions the viewer can move the stream to. Only
    // active sessions with a signed-in user are valid targets, and `current`
    // marks the session this process runs in. Empty means the host cannot
    // switch: HelloAck withholds kPermissionSessionSelect and every request is
    // answered Unsupported. Returning false fills the reason and reports
    // Failed.
    std::function<bool(std::vector<RemoteSession>& sessions, std::string*)> list_sessions;
    // Asks the serving backend to move the worker to `session_id`. The host has
    // already re-validated the id against list_sessions and the control lease.
    // Returning false fills the reason and reports Failed; true means the
    // session is ending and the worker restarts in the target.
    std::function<bool(uint32_t session_id, std::string*)> select_session;
};

class HostServer {
public:
    // Opens the listener synchronously, so a taken port or an unusable
    // certificate is reported before start(). Generates an access token when
    // the settings carry none.
    static std::unique_ptr<HostServer> create(HostServerConfig config, std::string* error);

    ~HostServer();
    HostServer(const HostServer&) = delete;
    HostServer& operator=(const HostServer&) = delete;

    // Starts the host thread. Call once.
    void start();
    // Asks the run to stop and waits for the thread. Safe to call twice.
    void stop();
    // Waits for the run to end on its own (serve_once or run_seconds).
    void wait();
    // False once the thread has finished.
    bool running() const;

    HostStatus status() const;
    std::vector<HostViewer> viewers() const;
    std::vector<HostResourceCleanup> resource_cleanup() const;
    // Queues a retry on the trusted host thread. The caller receives no
    // journal handle, path or native resource capability; the worker applies
    // the retry against its own retained owners and durable coordinator.
    bool request_cleanup_retry();
    bool request_cleanup_adjudication(const std::string& original_session,
        const ClientHello&, const HostSecurity::TicketRequest&, std::string* error);
    size_t durable_cleanup_retained() const;
    ControlCleanupRecoveryStatus durable_cleanup_recovery_status() const;
    std::vector<ControlRoleReceiptSnapshot> durable_control_role_receipts() const;
    // All ID-based actions fail for a departed connection. They never choose
    // another viewer, including a subsequent viewer on a sequential listener.
    bool set_permissions(uint64_t connection_id, PermissionMask permissions);
    bool send_chat(uint64_t connection_id, const std::string& text);
    // An authenticated service operator supplies an owned impersonation token.
    // Validation, hashing and opening then use that user's access rights.
    bool start_file_download(uint64_t connection_id, const std::string& utf8_path, std::string* error,
                             std::shared_ptr<void> file_access_token = {});
    bool disconnect_viewer(uint64_t connection_id);
    // Ends managed sessions that a control statement from the server
    // invalidates: policy_version > 0 closes sessions admitted under an older
    // policy version, kid closes sessions whose ticket was signed by that
    // issuer key. Sessions without an access ticket are untouched. Safe to
    // call from any thread.
    void revoke_managed_sessions(const std::string& reason, uint32_t policy_version,
                                 const std::string& kid = std::string());
    // The agent must persist the exact signed snapshot before this call.
    // Verified subject revision changes only end matching managed viewers.
    bool apply_control_policy(const std::vector<uint8_t>& signed_policy, std::string* error);
    // The token CLI/automation needs right now. Rotates after a one-time
    // session.
    std::string token() const;
    const std::string& runtime_id() const { return runtime_id_; }

    // Generates a new temporary password and returns it (empty in click and
    // service modes). Safe to call from the UI thread.
    std::string refresh_temporary_password();

    // Unexpired trusted devices, most recently used first.
    std::vector<TrustedDevice> trusted_devices() const;
    // Revoking and clearing also publish the new list through
    // trusted_devices_changed. Safe to call from the UI thread.
    bool revoke_trusted_device(const std::vector<uint8_t>& public_key);
    void clear_trusted_devices();

    // Asks the host thread to reduce or restore the current session's
    // permissions. The mask is clamped to what was granted at approval time
    // and to the settings gates; the viewer is told through PermissionUpdate.
    // Ignored while no session is streaming.
    void set_permissions(PermissionMask permissions);

    // Applies a lock-after-session-end choice made in the operator UI. The
    // listener also shares it with its workers, so the last viewer of a
    // multi-viewer host triggers the lock. Safe to call from the UI thread.
    void set_lock_after_session_end(bool enabled);
    // Publishes session-scoped strategy changes for connections admitted from
    // now on. Connected viewers keep their admission snapshot.
    void set_next_session_strategy(bool lock_after_session_end,
                                   uint32_t auto_disconnect_minutes);
    // Invalid managed strategy state blocks new admissions while the host can
    // stay alive to receive a repaired cache and write a failure receipt.
    void set_strategy_admission_allowed(bool allowed);
    void set_strategy_locked_preferences(uint32_t mask);

    // Host microphone an active voice call sends. Changing it restarts that
    // call's capture on the new device without ending the call: the viewer
    // keeps its decoder and sequence numbering. Empty selects the default
    // communications device. Safe to call from the UI thread; a listener also
    // shares the choice with its workers so every live call follows it.
    void set_voice_microphone(const std::string& device_id);

    // Queues one file to send to the current viewer. Only valid while a viewer
    // is streaming and file transfer is allowed; the host thread hashes the
    // file off the frame loop, offers it and streams it in budgeted chunks.
    // Returns false with `error` for an unusable path, an active transfer or
    // a missing session.
    bool start_file_download(const std::string& utf8_path, std::string* error);

    // Queues one chat line for the current viewer. Returns false for empty or
    // oversized UTF-8, or when no viewer is streaming. Safe to call from the
    // UI thread; the frame loop sends it on the control stream.
    bool send_chat(const std::string& text);

private:
    explicit HostServer(HostServerConfig config);

    void run();
    // Sequential host: one viewer at a time, with the listener kept across
    // sessions. Selected when settings_.max_viewers is 1.
    void run_single();
    // Concurrent host: the listener accepts up to settings_.max_viewers
    // connections and each one runs on its own HostServer worker.
    void run_multi();
    // Worker entry point for one accepted connection. It waits for the Hello
    // (the policy runs here), serves the session and reports its own audit
    // record.
    void run_adopted();
    // Shared body of a connected session: publishes the viewer, runs the
    // streaming or files-only loop, finishes the transport and writes the
    // audit record. `rotate_token` is false for a viewer worker, whose parent
    // rotates the one-time token once no viewer is left.
    bool serve_current_session(HostServerStats& stats, bool rotate_token,
                               std::string* error, bool* peer_left);
    // True once the ticket that admitted this session has reached its
    // server-signed deadline. The session loops treat it like an idle end:
    // the transport is drained and the worker exits without being restarted
    // on the same connection. Traffic never moves the deadline.
    bool ticket_lease_expired(const std::chrono::steady_clock::time_point& now);
    // Applies every queued v62 ticket renewal. On acceptance the session mask
    // is narrowed to the new ticket's ceiling and the lease moves to the new
    // expiry; on refusal the viewer is told why and the session must end.
    // Returns false when the session ends here; `error` stays empty for a
    // deliberate refusal, which is not a transport failure.
    bool apply_ticket_renewals(std::string* error);
    void enforce_control_role_policy();
    // Starts one worker for an accepted connection and makes it the focused
    // viewer for status() and the operator actions. `run_seconds_left` is what
    // remains of the listener's run budget (0 = unlimited): the worker ends its
    // own session at that deadline so the stream and audio finish with a FIN
    // instead of being torn down by the listener.
    void start_viewer(std::unique_ptr<QuicSession> connection, double run_seconds_left);
    // Joins and drops workers that finished. Runs on the parent host thread.
    void reap_viewers();
    // Stops and joins every viewer worker. Used when the listener goes away
    // and by the parent's shutdown path.
    void stop_viewers();
    // Copies the last served viewer's snapshot onto the listener, so a caller
    // that reads status() after wait() still sees the session counters and,
    // for a one-shot run, why the session ended.
    void remember_session(const HostStatus& session);
    // The viewer status(), send_chat() and the operator actions target: the
    // focused live worker, or null when nobody is streaming.
    std::shared_ptr<HostServer> focused_viewer() const;
    std::shared_ptr<HostServer> find_viewer(uint64_t connection_id) const;
    bool drain_chat(HostServerStats& stats, std::string* error);
    bool open_session(std::string* error);
    // Serves the connected viewer until the peer leaves, the run ends or an
    // error stops it. Returns false only for a failure, not for a normal
    // disconnect. `peer_left` distinguishes a vanished viewer.
    bool stream_session(HostServerStats& stats, std::string* error, bool* peer_left);
    // Serves a terminal, camera or port-forward-only session: no capturer or
    // encoder is started, and only that feature's control plane runs.
    bool control_session(SessionMode mode, HostServerStats& stats, std::string* error,
                         bool* peer_left);
    // Each connection keeps its control plane while subscribing to a
    // display-owned capture/encoder pipeline shared with same-display viewers.
    bool stream_desktop(HostServerStats& stats, std::string* error, bool* peer_left);
    // Each worker owns its viewer's clipboard and microphone state.
    bool clipboard_allowed() const;
    bool request_local_clipboard();
    bool clipboard_native() const {
        return !config_.clipboard_read && !config_.clipboard_read_files;
    }
    std::chrono::milliseconds clipboard_poll_interval() const;
    ClipboardWorker::Cancellation cancel_clipboard_work();
    // Drops the announced ".chast-clipboard/<index>" whitelist together with
    // the capture that backs it, so a later request cannot resolve an old
    // index against another copy. Callers clear the channel first when the
    // local clipboard itself changed.
    void clear_clipboard_file_share();
    void remember_local_clipboard();
    void apply_peer_clipboard(ClipboardContent content, HostServerStats& stats);
    void drain_peer(HostServerStats& stats);
    // The configured idle timeout; zero disables auto-disconnect. The test
    // hook wins over the persisted setting.
    std::chrono::steady_clock::duration idle_disconnect_timeout() const;
    long long idle_disconnect_seconds() const;
    // A viewer request that counts as activity resets the idle clock.
    void touch_viewer_activity();
    // Takes one completed clipboard job and applies its bookkeeping, including
    // counting a finished write. Callers about to cancel pending work drain it
    // first so an item the peer already placed is neither lost nor re-sent.
    void take_clipboard_result(ClipboardWorker::Result& result, bool& have_read,
                               HostServerStats& stats,
                               std::chrono::steady_clock::time_point now);
    void poll_clipboard(std::chrono::steady_clock::time_point now, HostServerStats& stats);
    void stop_microphone(HostServerStats& stats, const std::string& reason);
    void drain_microphone(HostServerStats& stats);
    // Host microphone uplink of a voice call. handle_voice_call_requests()
    // answers the viewer's control messages and owns the capture lifetime;
    // drain_voice_call() forwards encoded packets. Both run per worker, so
    // every connection can serve its own call independently of its display.
    void handle_voice_call_requests(HostServerStats& stats);
    void drain_voice_call(HostServerStats& stats);
    void stop_voice_call(HostServerStats& stats, const std::string& reason,
                         bool notify);
    // Applies the operator's microphone choice to the running call. Called on
    // the session thread from handle_voice_call_requests(); the UI thread only
    // queues the choice.
    void sync_voice_microphone(HostServerStats& stats);
    void restart_voice_call_microphone(HostServerStats& stats);
    // Opens and starts a voice-call capture. A pinned device that is missing
    // falls back to the default communications device, and `device_id` is
    // rewritten to the one actually opened.
    std::unique_ptr<IMicrophoneCapture> create_voice_capture(std::string& device_id,
                                                             std::string* error);
    bool send_sas_result(HostServerStats& stats, std::string* error, bool* peer_left);
    // Answers every pending HostActionRequest. The permission and the control
    // lease are checked here, not in the transport, so a viewer learns why an
    // action was refused. `notify` results also carry the resulting block
    // input state.
    bool handle_host_actions(HostServerStats& stats, std::string* error, bool* peer_left);
    // Answers every pending OsLoginRequest. The permission, the control lease,
    // the host setting and the desktop state are checked here, in that order,
    // immediately before the password is typed. The password is cleared as
    // soon as it has been handed over and is never logged.
    bool handle_os_login_requests(HostServerStats& stats, std::string* error,
                                  bool* peer_left);
    // Answers every pending SessionListRequest/SessionSelectRequest. The
    // permission, the control lease and the host setting are checked here, and
    // the session list is re-enumerated for every request so a stale id is
    // refused instead of switching into a session that is gone.
    bool handle_session_requests(HostServerStats& stats, std::string* error,
                                 bool* peer_left);
    // Answers every pending RemoteConfigRequest. The permission, the host's
    // allow_remote_config, the control lease and the persistence callback are
    // checked here; a refusal leaves every switch unchanged.
    bool handle_remote_config_requests(HostServerStats& stats, std::string* error,
                                       bool* peer_left);
    // Locks the console once the last viewer is gone, when the policy asks for
    // it. A host that is shutting down returns without touching the desktop.
    void lock_after_session_end_workstation();
    // Releases local input blocking if this session owns it. `notify` answers
    // an unsolicited denial, used when the permission is revoked mid-session;
    // the session-end guard passes false because the connection is going away.
    bool release_block_input(HostServerStats& stats, std::string* error, bool* peer_left,
                             bool notify);
    bool release_block_input_local();
    bool change_block_input(bool block, std::string* error);
    void record_block_input_cleanup(bool pending);
    // `retry` is kept with an unresolved entry when a desktop switch left
    // input on another desktop, so the obligation can heal after the worker.
    void record_input_cleanup(const InputCleanupStatus& status,
                              std::function<InputCleanupStatus()> retry = {});
    void record_transport_cleanup(const QuicTransportCleanupStatus& status);
    void cancel_and_record_clipboard_files();
    std::unique_ptr<IDxgiCapturer> track_media_capture(std::unique_ptr<IDxgiCapturer> capture);
    void record_media_cleanup();
    std::vector<MediaCleanupObservation> session_media_cleanup_;
    std::vector<std::shared_ptr<IElevationTask>> session_elevation_cleanup_;
    std::vector<DisplayCleanupObservation> session_display_cleanup_;
    void record_display_cleanup();
    std::vector<FileCleanupObservation> session_file_receive_cleanup_;
    std::vector<FileCleanupObservation> session_clipboard_staging_cleanup_;
    void record_file_receive_cleanup();
    std::unique_ptr<FileReceiver> make_file_receiver(FileReceiveOptions options, uint32_t transfer_id,
        bool clipboard, uint64_t* resume_offset, std::string* error);
    std::mutex file_source_cleanup_mutex_;
    std::vector<std::shared_ptr<FileSendCleanup>> session_file_sources_;
    std::atomic<int64_t> file_source_deadline_{(std::numeric_limits<int64_t>::max)()};
    void record_file_source_cleanup();
    void track_file_source(const std::shared_ptr<FileSendCleanup>& context);
    void update_file_source_deadline();
    void retire_file_source();
    void reap_file_hasher(bool wait = false);
    void close_file_reader();
    std::shared_ptr<FileReader> open_file_source(const std::filesystem::path&, const std::shared_ptr<FileSendCleanup>&,
        const std::shared_ptr<FileSendAccess>&, std::string*, uint64_t* modified_time = nullptr);
    void cancel_elevation_task(bool reset = false);
    void record_elevation_cleanup();
    std::shared_ptr<SharedWallpaper> wallpaper_pool_;
    // Retries retained desktop-switch input obligations on the current input
    // desktop and clears the ones that are now released. Without `force` at
    // most once per second. Helper and wallpaper cleanup use the same tick.
    void retry_input_cleanup(bool force);
    // Serves a viewer that asked for a file-transfer-only session: no capture,
    // encoder, display or audio exists. The same file machinery as a desktop
    // session runs in a short polling loop until the viewer leaves.
    bool file_session(HostServerStats& stats, std::string* error, bool* peer_left);
    bool handle_elevation_requests(std::string* error);
    std::shared_ptr<IElevationTask> elevation_task_;
    uint32_t elevation_request_ = 0;
    ElevationCode elevation_last_code_ = ElevationCode::Unsupported;
    std::chrono::steady_clock::time_point elevation_deadline_{};
    bool helper_capture_supported_ = false;
    std::string helper_capture_unavailable_reason_;
    bool sleep_unless_stopping(std::chrono::milliseconds duration);
    void log(const std::string& message);
    void publish_state(HostState state, const std::string& error = {});
    void publish_stats(const HostServerStats& stats);
    void publish_stream(const ServerInfo& info, size_t display_index,
                        const std::string& display_name);
    void publish_security_status();

    // Policy hooks handed to the transport. Evaluate one Hello; the transport
    // calls the approval wrapper only when the policy asks the operator.
    ClientAuthResult authenticate_client(const ClientRequest& request);
    ClientApproval approve_client(const ClientRequest& request);
    QuicAdmissionResult prepare_client_admission(const ClientRequest&, PermissionMask);
    void attach_cleanup_proofs(const std::shared_ptr<QuicClientAdmission>&,
        std::function<ControlCleanupProof()> wallpaper, std::function<ControlCleanupProof()> power);
    void commit_security();
    HostSecurity::Config security_config(const std::string& fingerprint);
    void refresh_security_config();
    PermissionMask policy_permissions() const;
    bool sync_remote_policy();
    bool reject_desktop_requests(std::string* error, bool camera_options = false);
    void publish_trusted_devices();

    HostServerConfig config_;
    HostSettings settings_;
    std::string runtime_id_;
    std::string cleanup_session_id_;
    uint64_t prepared_connection_id_ = 0;
    std::shared_ptr<ControlCleanupCoordinator> cleanup_coordinator_;
    std::vector<ClipboardWorker::Cancellation> session_clipboard_cancellations_;
    std::vector<ClipboardFileChannel::Cancellation> session_clipboard_file_cancellations_;
    uint64_t session_clipboard_cancellation_count_ = 0;
    uint64_t session_clipboard_file_cancellation_count_ = 0;
    // The policy outlives listener reopens so lockouts and the temporary
    // password survive a reconnect; a new HostServer replaces it. Viewer
    // workers share their parent's policy, which is thread-safe.
    std::shared_ptr<HostSecurity> security_;
    std::shared_ptr<std::atomic<PermissionMask>> permission_policy_;
    uint64_t remote_settings_version_ = 0;
    // The Result of the Hello currently being admitted. authenticate_client
    // and approve_client run on the same host thread, so committing after the
    // operator's decision cannot race another handshake.
    HostSecurity::Result pending_security_;
    // The mask the operator approved before the control lease stripped input.
    // The transport's permission ceiling is raised back to it once the stream
    // is announced, so a later lease transfer can grant input without ever
    // widening what was approved. `lease_stripped_input_` marks the temporal
    // strip (another viewer held control) as opposed to a policy exclusion.
    PermissionMask approved_permissions_ = 0;
    bool lease_stripped_input_ = false;
    // A UI request is queued instead of touching the session from that
    // thread; the frame loop applies it. The pair is only meaningful together,
    // so both fields are read and written under permission_mutex_.
    std::mutex permission_mutex_;
    std::atomic<bool> permission_update_pending_{false};
    std::atomic<PermissionMask> pending_permissions_{0};
    std::thread thread_;
    std::atomic<bool> stopping_{false};
    // Serializes local actions with session admission/retirement. The ID is
    // atomic only for registry lookup; actions recheck it under this mutex.
    mutable std::mutex operator_mutex_;
    std::atomic<uint64_t> connection_id_{0};
    std::atomic<bool> disconnect_requested_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> cleanup_retry_requested_{false};
    bool started_ = false;
    // True while this session's block-input action is in effect. The owner
    // retains the calling thread after the viewer departs, and retries failed
    // release there. The cleanup ledger also retains that owner until success.
    std::atomic<bool> block_input_active_{false};
    std::shared_ptr<BlockInputOwner> block_input_owner_;
    std::atomic<bool> strategy_admission_allowed_{true};
    std::atomic<uint32_t> strategy_locked_preferences_{0};
    // Captured when this viewer/session is admitted. A remote policy refresh
    // may prepare later sessions, but must not change what this session does
    // after its final viewer leaves.
    bool session_lock_after_end_ = false;
    uint32_t session_auto_disconnect_minutes_ = 0;
    uint32_t next_session_auto_disconnect_minutes_ = 0;

    // Owned by the host thread after start(); created in create(). A viewer
    // worker owns the accepted connection instead and leaves this null.
    std::unique_ptr<QuicSession> session_;
    // Shared coordination between the listener and its viewer workers: the
    // live count, the focused viewer and the single control lease. Null on a
    // sequential host.
    std::shared_ptr<ViewerRegistry> registry_;
    std::shared_ptr<HostCleanupLedger> cleanup_ledger_;
    uint64_t cleanup_connection_id_ = 0; // host thread; survives retiring the public ID
    // Viewer workers only. `self_` lets a worker register itself as focused;
    // `finished_` tells the parent its thread is about to end.
    std::weak_ptr<HostServer> self_;
    bool adopted_ = false;
    std::atomic<bool> finished_{false};
    std::vector<std::shared_ptr<HostServer>> viewers_;
    // The fallback listener feeds session_'s UDP port. Created once next to
    // the first session and kept across listener reopens because its target
    // address does not change; stopped before the session is destroyed.
    std::unique_ptr<CarrierServer> carrier_;
    bool run_clock_started_ = false;
    std::chrono::steady_clock::time_point run_start_;
    std::chrono::steady_clock::time_point last_viewer_activity_ =
        std::chrono::steady_clock::now();
    // v62: the monotonic deadline of the access ticket that admitted this
    // session. Set once after admission from the server-signed expiry and
    // never extended by traffic; max() means the session needs no ticket.
    std::chrono::steady_clock::time_point ticket_deadline_ =
        (std::chrono::steady_clock::time_point::max)();
    // True once ticket_lease_expired() ended this session, so the finish step
    // does not give the peer the usual stats grace: the lease, not the viewer,
    // ended it and the transport must close promptly.
    bool ticket_expired_ = false;
    // What the admitted ticket bound to this connection: the host challenge,
    // the Hello nonce and the client key. A renewal re-proves all three, so a
    // ticket for another viewer cannot extend this session.
    std::array<uint8_t, kTicketProofHostNonceSize> ticket_host_nonce_{};
    std::vector<uint8_t> ticket_client_nonce_;
    std::array<uint8_t, kTicketClientKeySize> ticket_client_key_{};
    // True once a refused renewal ended the session; the finish step then
    // skips the usual stats grace, like an expired lease.
    bool ticket_renew_failed_ = false;
    // What an online revocation matches: the issuer key that signed the
    // admitted ticket and the policy version it carried; a renewal replaces
    // both. Only a ticket-admitted session is managed. Guarded by
    // ticket_meta_mutex_ because the tunnel event thread reads them while the
    // host thread admits or renews.
    mutable std::mutex ticket_meta_mutex_;
    bool managed_session_ = false;
    std::string ticket_key_id_;
    uint32_t ticket_policy_version_ = 0;
    std::string ticket_subject_;
    std::array<uint8_t,32> ticket_control_role_revision_{};

    // The operator download. Queued by the UI, hashed off the frame loop,
    // then offered and streamed from the host thread.
    struct FileSend {
        enum class Stage {
            kNone,
            kHashing,
            kReady,
            kOffered,
            kSending,
            kFinishing,
            kDone,
            kFailed,
        };
        Stage stage = Stage::kNone;
        uint32_t transfer_id = 0;
        std::string path;
        std::shared_ptr<FileSendAccess> file_access_token;
        std::shared_ptr<FileSendCleanup> cleanup;
        std::shared_ptr<FileReader> reader;
        bool clipboard = false;
        std::string name;
        std::string error;
        uint64_t size = 0;
        uint64_t sent = 0;
        uint64_t resume_offset = 0;
        // The file's last-write time in Unix seconds, read while hashing. The
        // viewer's conflict prompt uses it for its identical-file hint.
        uint64_t modified_time = 0;
        // The viewer answered FileAnswer{Conflict}: the offer waits for a
        // FileConflictAnswer and the ordinary offer timeout does not apply.
        bool conflict_pending = false;
        std::array<uint8_t, 32> digest{};
        std::chrono::steady_clock::time_point answer_time;
        // A stream write can fail because the viewer cancelled: its reset
        // closes the stream before its FileResult is drained. Such an error
        // stays uncounted until this deadline so the queued cancel can claim
        // it; an epoch value counts immediately.
        std::chrono::steady_clock::time_point failure_deadline;
        // Whether the deferred error still has to be reported to the viewer
        // when it is finally booked as a failure.
        bool report_failure = false;
        // Set once the frame loop has counted this failure, so a terminal
        // state is not tallied again on every pass.
        bool counted = false;
    };
    void publish_download();

    mutable std::mutex download_mutex_;
    FileSend send_;
    std::thread send_hasher_;
    std::atomic<bool> send_hasher_cancel_{false};
    uint32_t next_send_id_ = 1;
    uint32_t allocate_file_send_id(); // Caller holds download_mutex_.
    std::string pending_download_path_;
    bool pending_download_clipboard_ = false;
    std::shared_ptr<FileSendAccess> pending_download_token_;
    std::shared_ptr<FileSendCleanup> pending_download_cleanup_;
    std::shared_ptr<FileReader> pending_download_reader_;
    uint64_t pending_download_modified_time_ = 0;
    // Preassigned for a viewer-requested download so the answer can name the
    // transfer id before hashing starts; 0 for an operator download.
    uint32_t pending_download_transfer_id_ = 0;

    // The files named by the last FileList clipboard item the host announced
    // or received. The order is the viewer's ".chast-clipboard/<index>"
    // download key; the identity (ordered names, folder layout and sizes)
    // stops a staged CF_HDROP write from being announced straight back.
    mutable std::mutex clipboard_files_mutex_;
    std::vector<std::string> clipboard_file_paths_;
    std::vector<ClipboardFileEntry> clipboard_file_entries_;
    // The capture that produced the announced list. Cancelled when the
    // clipboard is cleared or replaced, so a delayed download request cannot
    // serve another copy's file under an old index.
    std::shared_ptr<ClipboardVirtualFiles> clipboard_file_source_;
    uint64_t last_file_identity_ = 0;
    uint64_t last_file_source_version_ = 0;
    uint64_t last_peer_clipboard_seq_ = 0;
    std::vector<ClipboardFileEntry> last_file_entries_;
    std::vector<std::string> last_file_paths_;

    // The viewer's clipboard file list being staged (protocol v34). One list at
    // a time; the staging directory outlives the completed list because the
    // host's CF_HDROP points into it, and is removed when the next list starts
    // or the session ends.
    struct ClipboardIncoming {
        bool active = false;
        std::string directory;  // staging root (UTF-8)
        std::shared_ptr<ClipboardStaging> staging;
        std::shared_ptr<ControlCleanupFileTree> durable_tree;
        std::shared_ptr<ControlCleanupBarrierJournal> durable_barrier;
        std::shared_ptr<DurableClipboardFileTreeState> durable_state;
        std::vector<FileCleanupObservation> durable_receivers;
        bool has_tree() const { return staging || durable_state; }
        std::vector<ClipboardFileEntry> entries;
        std::vector<std::string> landed;  // final path per entry
        // Per entry: the staging directory below the root and the CF_HDROP
        // top-level item, both relative to the root.
        std::vector<std::string> relative;
        std::vector<std::string> top_relative;
        size_t next = 0;
        uint64_t identity = 0;
    };
    ClipboardIncoming clipboard_incoming_;

    // ----- file transfer shared by both session kinds -----
    //
    // stream_session calls poll_files() once per frame; file_session calls it
    // from its own loop. Everything here runs on the host thread.

    // Picks up the receive directory and audit reference and resets the
    // per-session download throttle. Called once when a session starts.
    void begin_file_session();
    // Aborts an incomplete upload (keeping its .part file), joins the hashing
    // thread and leaves a truthful terminal state for the tray. Idempotent.
    void end_file_session();
    void poll_files(HostServerStats& stats);
    bool file_transfer_allowed() const;
    bool clipboard_transfer_allowed() const;
    // Records the viewer's announced clipboard list and creates its staging
    // directory; a previous list (and its in-flight upload) is dropped first.
    bool begin_clipboard_incoming(const std::vector<ClipboardFileEntry>& entries,
                                  HostServerStats& stats, std::string* error);
    void reset_clipboard_incoming(bool remove_directory);
    // All announced files landed: puts the top-level items on the host
    // clipboard and suppresses the echo the next local poll would see.
    void finish_clipboard_incoming(HostServerStats& stats);
    void drain_file_offers(HostServerStats& stats);
    // Applies every viewer decision that arrived for a held offer, in either
    // direction, and starts or ends the transfer it belongs to.
    void drain_file_conflicts(HostServerStats& stats);
    void answer_held_upload(const FileConflictAnswer& answer, HostServerStats& stats);
    void answer_held_download(const FileConflictAnswer& answer, HostServerStats& stats);
    // Opens the local file and moves the offer into the streaming stage. Used
    // by an Ok FileAnswer and by an Overwrite decision.
    void start_file_send(uint32_t transfer_id, uint64_t resume_offset,
                         HostServerStats& stats);
    void drain_file_data(HostServerStats& stats);
    void drain_file_cancel(HostServerStats& stats);
    void drain_file_browse(HostServerStats& stats);
    void drive_file_download(HostServerStats& stats);
    void end_upload(FileCode code, const std::string& reason, bool keep_partial,
                    bool report, HostServerStats& stats);
    void send_file_failure(const std::string& message, bool report,
                           HostServerStats& stats, bool cancelled = false);
    // A stream write failed, but the viewer may have cancelled first: keep the
    // error uncounted for a short grace so the queued cancel can claim it.
    void note_file_send_error(const std::string& message, bool report,
                              HostServerStats& stats);
    void audit_upload(const std::string& name, uint64_t bytes, bool success,
                      const std::string& detail);
    // Records a refused Hello in the audit spool. A blocked peer retries in a
    // loop, so repeats of the same address and refusal are suppressed for a
    // short interval instead of flooding the spool.
    void audit_denial(const std::string& address, AccessDenial denial,
                      const std::string& reason);
    bool should_audit_denial(const std::string& key, int64_t now_unix);

    // The viewer's incoming upload. One transfer at a time: the receiver owns
    // the .part file and the answer goes out only after the name, free space
    // and resume state checked out.
    struct ActiveUpload {
        FileOffer offer;
        std::unique_ptr<FileReceiver> receiver;
        std::chrono::steady_clock::time_point answer_time;
        uint64_t written = 0;
        // A clipboard-marked offer stages into the announced list's directory
        // and never touches the receive directory (protocol v34).
        bool clipboard = false;
        size_t clipboard_entry = 0;
    };

    std::unique_ptr<ActiveUpload> upload_;
    // Closed regular receivers whose partials may receive a late FileCancel.
    std::map<uint32_t, std::shared_ptr<FileReceiver>> preserved_uploads_;
    // A viewer upload whose destination already holds the name (v69). The
    // host creates nothing and answers nothing until the viewer decides; so
    // no timeout runs while a person is looking at the prompt.
    struct HeldUpload {
        FileOffer offer;
        std::string root;
        std::string relative;
    };
    std::unique_ptr<HeldUpload> held_upload_;
    std::string file_receive_directory_;
    // Browse roots for this session. Empty keeps the receive directory as the
    // only root; otherwise the top level lists the receive directory (when it
    // exists) and every configured share.
    std::vector<FileShareRoot> file_shares_;
    // The id the current session's audit records carry: the viewer's
    // reference, or one the host generated when the viewer sent none.
    std::string session_audit_ref_;
    bool session_audit_ref_absent_ = false;
    std::string file_audit_ref_;
    bool file_audit_ref_absent_ = false;
    // Shared by the listener and every accepted worker, so reconnects cannot
    // reset the refusal throttle. Also used by the single-viewer listener.
    struct DenialAuditState {
        std::mutex mutex;
        std::map<std::string, int64_t> records;
    };
    std::shared_ptr<DenialAuditState> denial_audit_ = std::make_shared<DenialAuditState>();
    std::shared_ptr<FileReader> download_stream_;
    double download_tokens_ = 0.0;
    std::chrono::steady_clock::time_point download_token_time_;

    // Chat queued by the operator UI. Cleared when a session starts so a line
    // typed while nobody was connected never reaches the next viewer.
    mutable std::mutex chat_mutex_;
    std::deque<std::string> pending_chat_;

    // Guards operator access while a connection is being torn down.
    std::mutex session_mutex_;

    // Clipboard baseline and microphone pipeline of this worker's viewer.
    bool clipboard_was_allowed_ = false;
    // A delayed clipboard owner or a slow copied folder must not stall
    // capture, control requests or permission revocation. Only the session
    // thread consumes results; callbacks own their lifetime independently.
    std::unique_ptr<ClipboardWorker> clipboard_worker_;
    std::unique_ptr<ClipboardFileChannel> clipboard_channel_;
    std::shared_ptr<ClipboardVirtualFiles> pending_virtual_files_;
    uint64_t clipboard_epoch_ = 0;
    bool clipboard_baseline_pending_ = true;
    // One-shot: after the opening baseline is recorded, send it once so the
    // viewer starts with the host's current item instead of waiting for its
    // first change (the baseline exists only to suppress stale history on
    // later reads).
    bool clipboard_initial_send_ = false;
    bool clipboard_write_pending_ = false;
    bool clipboard_write_inflight_ = false;
    bool clipboard_write_is_files_ = false;
    unsigned clipboard_write_attempts_ = 0;
    ClipboardContent pending_clipboard_content_;
    std::vector<std::string> pending_clipboard_paths_;
    std::chrono::steady_clock::time_point clipboard_write_retry_{};
    ClipboardContent last_clipboard_;
    uint64_t last_clipboard_hash_ = 0;
    uint64_t clipboard_seq_ = 1;
    std::chrono::steady_clock::time_point next_clipboard_poll_{};
    uint64_t clipboard_listener_ = 0;
    uint64_t clipboard_seen_generation_ = 0;
    std::unique_ptr<IAudioDecoder> microphone_decoder_;
    std::unique_ptr<IAudioPlayer> microphone_player_;
    AudioInfo microphone_info_;
    bool microphone_broken_ = false;
    // All viewers feed the reference used by the shared loopback echo canceller.
    std::shared_ptr<AudioReference> audio_reference_;
    // Incoming playback from every viewer feeds one host-wide voice reference,
    // including calls with system sound disabled. Its lifetime follows
    // playback, not voice capture, so changing microphones retains a live
    // reference. A worker without a registry keeps a private one.
    std::shared_ptr<AudioReference> voice_reference_ = std::make_shared<AudioReference>();
    // True between acquire() at player start and release() at player stop.
    bool microphone_reference_acquired_ = false;

    // Voice call of this worker's viewer. The capture is created when the
    // viewer asks and stopped on close, permission loss or capture failure.
    std::unique_ptr<IMicrophoneCapture> voice_capture_;
    AudioInfo voice_info_;
    uint64_t voice_next_seq_ = 0;
    uint64_t voice_request_id_ = 0;
    uint64_t voice_send_drops_ = 0;
    bool voice_dsp_failure_logged_ = false;
    std::string voice_dsp_error_logged_;
    // Microphone chosen from the tray. The UI thread queues it here; the
    // session thread swaps the capture and clears the pending flag.
    std::mutex voice_microphone_mutex_;
    std::string pending_voice_microphone_;
    bool voice_microphone_pending_ = false;

    mutable std::mutex status_mutex_;
    HostStatus status_;
};

}  // namespace chast
