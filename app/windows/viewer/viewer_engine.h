#pragma once

// Client-side viewer engine for the Flutter shell:
//
//   QUIC client -> VPL decoder (D3D11 NV12) -> GPU surface texture
//
// The engine owns one worker thread and is deliberately independent of
// Flutter. The UI polls Snapshot() for state and counters; decoded pictures are
// pushed to the sink from the worker thread as D3D11 textures while the
// decoder still owns the surface.

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "chast/audio.h"
#include "chast/encoder.h"
#include "chast/file_transfer.h"
#include "chast/protocol.h"
#include "display_video_receiver.h"

struct ID3D11Device;
struct ID3D11Texture2D;

namespace chast {
struct ClipboardContent;
class ClipboardWorker;
class ClipboardVirtualFiles;
class DeviceIdentity;
class FileReceiver;
class PortForwardClient;
class QuicSession;
}

namespace chast_viewer {

class FrameSink {
public:
    virtual ~FrameSink() = default;
    // The D3D11 device shared with the decoder and the renderer.
    virtual ID3D11Device* device() = 0;
    virtual chast::VideoCodecMask DecodingCodecs() { return chast::supported_decoder_codecs(device()); }
    virtual chast::VideoCodecMask Decoding444Codecs() { return 0; }
    // Called on the session thread with the decoder's NV12 texture and the
    // array slice that holds the picture. Returns true when the frame was
    // published to Flutter, false when it was dropped. Fatal display failures
    // are reported through error().
    virtual bool OnGpuFrame(ID3D11Texture2D* nv12, uint32_t subresource, uint32_t width,
                            uint32_t height, uint32_t crop_x, uint32_t crop_y,
                            uint64_t pts_ms) = 0;
    // Copies the most recently published picture into system memory as
    // top-down BGRA. Called on the session thread, so it never races with
    // OnGpuFrame. Returns false before the first picture or when the readback
    // fails, with the reason in `error`.
    virtual bool CaptureBgra(std::vector<uint8_t>& bgra, uint32_t& width, uint32_t& height,
                             std::string* error) {
        (void)bgra;
        (void)width;
        (void)height;
        if (error != nullptr) {
            *error = "this frame sink cannot capture pixels";
        }
        return false;
    }
    virtual std::string error() const = 0;
    // True when error() names a lost device rather than a frame the sink can
    // retry. Only such sinks can be rebuilt by Reset().
    virtual bool fatal() const { return false; }
    // Drops and re-creates the device-backed pipeline. Returns false with
    // error() set when the device cannot be initialized again.
    virtual bool Reset() { return false; }
};

enum class ViewerState {
    kIdle,
    kConnecting,
    kHandshaking,
    kStreaming,
    kEnded,
    kFailed,
};

// How the viewer reaches the host. Auto tries QUIC briefly, then the TCP
// carrier and finally the WebSocket carrier; the forced modes skip the paths
// before them, which lets a test or an operator choose one deliberately.
// Every mode runs the same QUIC session, TLS and pinning end to end.
enum class ViewerTransport {
    kAuto,
    kQuic,
    kTcp,
    kWebSocket,
};

// The viewer's upload queue, as the UI shows it. kHashing covers both waiting
// for a folder to expand and the local SHA-256 pass that precedes the offer;
// kConflict means the host holds the offer until the operator answers the
// same-name prompt; the last two are terminal states of the most recent
// attempt (the local file is never modified).
enum class FilePhase {
    kIdle = 0,
    kHashing = 1,
    kOffered = 2,
    kSending = 3,
    kDone = 4,
    kFailed = 5,
    kConflict = 6,
};

// One remote console's life on the viewer. Requesting covers the round trip
// from OpenTerminal() to the host's answer; Ended means the host stopped the
// console (its code and reason are in the status) and every byte it printed
// was already queued for TakeTerminalOutput().
enum class TerminalPhase {
    kClosed = 0,
    kRequesting = 1,
    kOpen = 2,
    kEnded = 3,
    kFailed = 4,
};

// One console slot's life. `service_id` is non-zero while a persistent console
// is alive; it names what a later session can attach to and clears when the
// console ends or its open is refused.
struct ViewerTerminalStatus {
    TerminalPhase phase = TerminalPhase::kClosed;
    int code = 0;
    std::string reason;
    std::string error;
    uint16_t columns = 0;
    uint16_t rows = 0;
    uint64_t bytes = 0;
    uint64_t updates = 0;
    uint32_t service_id = 0;
};

// One camera the viewer is watching. Listing covers the round trip of a list
// request, Starting covers StartCamera until the host's answer, and Streaming
// means the CCAM stream is open. Stopped is terminal: the viewer asked to
// stop or the host ended the stream (a device failure has no wire reason, so
// camera_reason explains a host-initiated ending). Failed carries the host's
// CameraCode and wording for a refusal, or a local error.
enum class CameraPhase {
    kIdle = 0,
    kListing = 1,
    kListed = 2,
    kStarting = 3,
    kStreaming = 4,
    kStopped = 5,
    kFailed = 6,
};

// One viewer-side port-forward rule: the local listener and the host target it
// is relayed to. A rule is active once the host accepted the target; a refused
// or failed one stays in the list with `error` set until the operator removes
// it, so a rejection is visible instead of silently disappearing.
struct ViewerPortForwardRule {
    uint32_t rule_id = 0;
    bool active = false;
    uint16_t local_port = 0;
    std::string remote_host;
    uint16_t remote_port = 0;
    uint64_t connections = 0;
    uint64_t failures = 0;
    uint64_t bytes_up = 0;
    uint64_t bytes_down = 0;
    std::string error;
};

struct ViewerStatus {
    chast::ElevationState elevation;
    uint64_t elevation_updates = 0;
    ViewerState state = ViewerState::kIdle;
    std::string error;
    std::string host;
    uint16_t port = 0;
    // The path the session actually uses: "quic" (UDP), "tcp" or "ws". It is
    // the requested mode while connecting and the settled path afterwards.
    // transport_error carries the paths that were abandoned before this one,
    // so the UI can say why it fell back.
    std::string transport = "quic";
    std::string transport_error;
    chast::VideoCodec codec = chast::VideoCodec::H264;
    chast::VideoChroma chroma = chast::VideoChroma::Yuv420;
    // The encoded picture size, which is what the decoder produces and the
    // texture holds. `source_width`/`source_height` are the captured desktop
    // size; pointer positions and input events travel in that space, so the
    // UI maps them with these while it draws the smaller picture.
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t source_width = 0;
    uint32_t source_height = 0;
    uint32_t framerate = 0;
    uint32_t server_bitrate = 0;
    std::string decoder;
    std::string server_encoder;
    // SHA-256 of the certificate the server presented, uppercase hex without
    // separators. Empty until a certificate arrived; also set when the
    // connection was rejected for not matching the pinned one, so the UI can
    // offer the new identity.
    std::string server_fingerprint;
    // Lowercase hex reference generated for this session and carried in Hello.
    // The host copies it into its inbound audit record; the UI reports it with
    // the session and file events, so the service merges both sides into one
    // row. Empty only when the CSPRNG failed.
    std::string audit_ref;
    // The server's AccessDenied code when it refused the Hello: one of
    // chast::AccessDenial, or 0 when it never did. The UI turns this into its
    // own wording; `error` carries the server's reason.
    int denial = 0;
    uint64_t received = 0;
    uint64_t decoded = 0;
    uint64_t keyframes = 0;
    uint64_t published = 0;
    uint64_t crc_errors = 0;
    uint64_t decode_errors = 0;
    uint64_t protocol_errors = 0;
    uint64_t gaps = 0;
    uint64_t bytes = 0;
    double fps = 0.0;
    double kbps = 0.0;
    // Link quality from LatencyProbe/Reply. Both stay 0 until the first reply
    // (and, for latency_ms, the first frame after it); latency_ms is the age
    // of the most recent frame from host capture to local receipt, after
    // correcting for the measured clock offset.
    double rtt_ms = 0.0;
    double latency_ms = 0.0;
    uint64_t elapsed_ms = 0;
    bool video_finished = false;
    // The host answered with a file-transfer-only session: no video, audio,
    // input or pointer stream exists, and the file browser is the session.
    // `state` still reaches kStreaming once the host accepted the Hello.
    bool files_only = false;
    // v41: the session has no screen stream at all (files_only included) and
    // `session_mode` names what it serves: "desktop", "file_transfer",
    // "terminal", "camera" or "port_forward".
    bool control_only = false;
    std::string session_mode = "desktop";
    // The permission mask the host last announced (chast::PermissionBit) and
    // how many masks have been applied, including the one from HelloAck. The
    // UI compares the mask to explain a live revocation.
    chast::PermissionMask permissions = 0;
    uint64_t permission_updates = 0;
    // Input gate and coordinate origin from HelloAck. `origin_x`/`origin_y`
    // are the captured output's top-left in virtual-desktop pixels; the UI
    // adds them to the source-space pointer position.
    bool input_enabled = false;
    int32_t origin_x = 0;
    int32_t origin_y = 0;
    uint64_t input_sent = 0;
    uint64_t input_failed = 0;
    // Clipboard gate from HelloAck. Changes are read from and written to the
    // local Win32 clipboard by a background worker; the counters cover every
    // rich item exchanged this session. `clipboard_*_formats` is a bitmask of
    // chast::ClipboardFormat (1 << id) for the most recent item each way.
    bool clipboard_enabled = false;
    chast::ClipboardDirection clipboard_direction = chast::ClipboardDirection::Both;
    uint64_t clipboard_sent = 0;
    uint64_t clipboard_received = 0;
    uint64_t clipboard_failed = 0;
    uint32_t clipboard_sent_formats = 0;
    uint32_t clipboard_received_formats = 0;
    // The viewer's current or most recent upload. `file_phase` is a FilePhase
    // value; `file_sent` counts bytes streamed in this attempt (resume offset
    // included). A failure keeps the local file in place and explains itself
    // in `file_error`. `file_relative_path` is the folder below the host's
    // receive root and `file_queue` counts the entries not yet finished,
    // including the current one. The counters cover the whole session.
    FilePhase file_phase = FilePhase::kIdle;
    std::string file_name;
    std::string file_relative_path;
    uint32_t file_queue = 0;
    uint64_t file_size = 0;
    uint64_t file_sent = 0;
    std::string file_error;
    // The last entry that left the queue. The page pairs this name and reason
    // with the counters below, because the active entry may already be the
    // next file by the time it polls.
    std::string last_file_name;
    std::string last_file_error;
    uint64_t files_sent = 0;
    uint64_t file_failures = 0;
    // Uploads the viewer dropped through CancelUploads(); counted apart from
    // failures so the page can word a user cancel as cancelled.
    uint64_t file_cancels = 0;
    // The host's most recent download. The bytes are written to the receive
    // directory as they arrive, so `download_received` counts bytes on disk;
    // a resume starts at the partial length already on disk.
    FilePhase download_phase = FilePhase::kIdle;
    std::string download_name;
    // The finished file's path on this viewer; empty until the download is
    // renamed into place.
    std::string download_path;
    uint64_t download_size = 0;
    uint64_t download_received = 0;
    std::string download_error;
    uint64_t files_received = 0;
    uint64_t file_receive_failures = 0;
    // Downloads the viewer stopped through CancelDownload(); counted apart
    // from receive failures so the page can word a user cancel as cancelled.
    uint64_t download_cancels = 0;
    // True while the transfer belongs to an ordinary single-file request. A
    // folder walk has CancelDirectoryDownload() and clipboard transfers follow
    // the clipboard permission, so CancelDownload() only acts when this is set.
    bool download_cancellable = false;
    // Same-name handling (protocol v69). A held offer waits for the operator:
    // `file_conflict_download` says whether it is a host download this viewer
    // would receive or a viewer upload the host is holding. The identical flag
    // and the existing file's size and modification time (Unix seconds) come
    // from the side that found the clash. `file_conflict_policy` is the
    // remembered choice for the rest of the queue (0 ask, 1 overwrite,
    // 2 skip). `file_conflicts` counts the prompts shown; entries the operator
    // kept are counted apart from failures in files_skipped/downloads_skipped.
    bool file_conflict_pending = false;
    bool file_conflict_download = false;
    uint32_t file_conflict_transfer_id = 0;
    std::string file_conflict_name;
    uint64_t file_conflict_size = 0;
    bool file_conflict_identical = false;
    uint64_t file_conflict_existing_size = 0;
    uint64_t file_conflict_existing_time = 0;
    int file_conflict_policy = 0;
    uint64_t file_conflicts = 0;
    uint64_t files_skipped = 0;
    uint64_t downloads_skipped = 0;
    // Shared-folder browsing. The entries themselves are taken through
    // TakeFileList(); these fields describe the newest answer so a page can
    // update without copying the list. `file_list_directory` echoes the
    // request and `file_list_error` explains a refusal or send failure.
    uint64_t file_list_answers = 0;
    std::string file_list_directory;
    uint32_t file_list_entries = 0;
    bool file_list_truncated = false;
    std::string file_list_error;
    // The newest viewer-initiated download request. Ok means the host queued
    // the transfer and its offer will show up in download_*; a refusal keeps
    // the host's reason here.
    uint64_t file_download_answers = 0;
    int file_download_code = 0;
    uint32_t file_download_transfer_id = 0;
    std::string file_download_path;
    std::string file_download_error;
    // The newest file-operation answer (new folder, rename or remove). Ok means
    // the host applied it; `file_op_path` echoes the entry it applied to and
    // `file_op_error` explains a refusal. The page reloads its listing when
    // the counter moves.
    uint64_t file_op_answers = 0;
    int file_op_code = 0;
    std::string file_op_path;
    std::string file_op_error;
    // A folder download walks the browsed tree with ordinary list and download
    // requests. Files land below `folder_download_destination`, mirroring the
    // remote folders under the folder's own name; `folder_download_files_total`
    // grows as folders are listed. When the walk ends,
    // `folder_download_answers` moves and `folder_download_code` carries the
    // outcome (0 done, 1 failed, 2 cancelled) with the reason in
    // `folder_download_error`.
    bool folder_download_active = false;
    std::string folder_download_name;
    std::string folder_download_destination;
    uint64_t folder_download_files_total = 0;
    uint64_t folder_download_files_done = 0;
    std::string folder_download_current;
    // Entries the running walk was asked for. 1 is one entry; higher counts
    // are a batch of selected files and folders. `folder_download_batch`
    // separates a multi-select batch (even of one file) from the folder row's
    // recursive download, so the page words its progress correctly.
    uint32_t folder_download_roots = 0;
    bool folder_download_batch = false;
    uint64_t folder_download_answers = 0;
    int folder_download_code = 0;
    std::string folder_download_error;
    // Pointer: updates received, and whether one is waiting for the UI. The
    // sprite is deliberately not part of ViewerStatus: it can be a quarter of
    // a megabyte and the UI polls the status four times a second, so it is
    // taken separately through TakeCursor().
    uint64_t cursor_updates = 0;
    bool cursor_pending = false;
    // System sound from the host. `audio_announced` mirrors the server's gate;
    // `audio_enabled` means the local decoder and renderer are also running.
    // A local pipeline that failed while video kept going explains itself in
    // `audio_error`. All counters cover the current session.
    bool audio_announced = false;
    bool audio_enabled = false;
    bool audio_muted = false;
    uint32_t audio_sample_rate = 0;
    uint32_t audio_channels = 0;
    uint32_t audio_bitrate = 0;
    uint64_t audio_received = 0;
    uint64_t audio_decoded = 0;
    uint64_t audio_errors = 0;
    uint64_t audio_underruns = 0;
    // Endpoint rebuilds the renderer performed after a loss or a default
    // output change. `audio_recovering` means it is between rebuilds now;
    // the audio stream itself stays up, so this is not an error.
    uint64_t audio_recoveries = 0;
    bool audio_recovering = false;
    uint32_t audio_buffer_ms = 0;
    // Audio playout latency on the host clock (capture to scheduled render)
    // and the skew against `latency_ms`: positive means audio reaches the
    // viewer later than a video frame captured at the same moment. Negative
    // until a block has played, a clock offset exists and a frame age was
    // measured.
    double audio_latency_ms = -1.0;
    double av_skew_ms = -1.0;
    // Scheduled silence between written blocks and blocks discarded after a
    // missed slot or queue overflow. These mirror the CLI playback line; the
    // dual-machine audio acceptance compares starved time across playout
    // strategies, so the overlay has to show it too.
    uint64_t audio_starved_ms = 0;
    uint64_t audio_dropped = 0;
    std::string audio_error;
    // The playback endpoint the player is using: empty follows the default
    // output. Selecting another one rebuilds the player but keeps the decoder
    // and the last clock offset. `audio_device_name` is the endpoint's
    // friendly name, or empty when the default (or an unavailable id) is in
    // use; a fallback to the default after a failed open is explained in
    // `audio_error`.
    std::string audio_device;
    std::string audio_device_name;
    // Microphone processing switches, both on by default. AEC uses the system
    // audio this viewer plays as its reference; changing either switch
    // reopens the capture within one poll. The counters below cover the
    // session and count near-end frames processed with each switch enabled.
    bool audio_aec = true;
    bool audio_noise_suppression = true;
    uint64_t microphone_aec_frames = 0;
    uint64_t microphone_ns_frames = 0;
    // Microphone uplink to the host's speakers. `microphone_authorized`
    // mirrors the host permission; `microphone_enabled` means the local
    // capture thread and the CMIC stream are running. `microphone_device` is
    // the endpoint id the capture is pinned to (empty selects the default
    // communications device) and `microphone_name` is what the picker shows.
    // Failures never touch video or system sound and explain themselves in
    // `microphone_error`.
    bool microphone_authorized = false;
    bool microphone_enabled = false;
    std::string microphone_device;
    std::string microphone_name;
    uint64_t microphone_packets = 0;
    uint64_t microphone_dropped = 0;
    uint64_t microphone_errors = 0;
    uint64_t microphone_recoveries = 0;
    bool microphone_recovering = false;
    std::string microphone_error;
    // Voice call (protocol v37): `voice_authorized` mirrors the host
    // microphone permission, `voice_enabled` means the call is established,
    // `voice_playback_enabled` reports the local output, and `voice_pending` covers the
    // request/answer round trip. `voice_error` explains a refusal or a
    // host-initiated close. Uplink and downlink are independent: this call
    // never changes the system audio path.
    bool voice_authorized = false;
    bool voice_enabled = false;
    bool voice_playback_enabled = false;
    std::string voice_device;
    std::string voice_device_name;
    bool voice_pending = false;
    uint64_t voice_packets = 0;
    uint64_t voice_dropped = 0;
    uint64_t voice_errors = 0;
    std::string voice_error;
    // Privacy mode hides the host's own screen while the stream continues.
    // `privacy_supported` mirrors the host's permission; `privacy_enabled` is
    // the overlay state from the most recent PrivacyModeState, and every
    // session starts off. A refusal or a host-initiated disable explains itself
    // in `privacy_error`; `privacy_updates` lets the UI pair an answer with the
    // poll that saw it.
    bool privacy_supported = false;
    bool privacy_enabled = false;
    int privacy_code = 0;
    std::string privacy_error;
    uint64_t privacy_updates = 0;
    // Virtual display management (protocol v47). `display_control` is the most
    // recent DisplayControlState, including the session-stable output ids and
    // which of them are active. `display_control_busy` covers the
    // request/answer round trip, and `display_control_updates` pairs an answer
    // with the poll that saw it.
    chast::DisplayControlState display_control;
    uint64_t display_control_updates = 0;
    bool display_control_busy = false;
    // Which desktop the host's video is capturing. Secure means the lock
    // screen, UAC or a credential prompt is up; the picture pauses while the
    // host cannot follow it and resumes when the user desktop returns.
    chast::DesktopKind desktop = chast::DesktopKind::Default;
    uint64_t desktop_updates = 0;
    // Secure Attention Sequence (Ctrl+Alt+Del). The host answers every request
    // with one SasResult; `sas_code` is that answer (0 = Ok), `sas_error` its
    // explanation, and `sas_updates` lets the UI pair one answer with a poll.
    int sas_code = 0;
    std::string sas_error;
    uint64_t sas_updates = 0;
    // Host control (protocol v38): remote restart, console lock and local
    // input blocking. `restart_supported`/`block_input_supported` mirror the
    // host's permissions; `block_input_active` is the state the host last
    // reported. `host_action_action` names the answered action (1 restart,
    // 2 lock, 3 block input); `host_action_code` is its HostActionResult code
    // (0 = Ok), and `host_action_updates` pairs an answer with one poll. The
    // host also sends an unsolicited BlockInput denial when it releases the
    // block itself.
    bool restart_supported = false;
    bool block_input_supported = false;
    bool block_input_active = false;
    int host_action_action = 0;
    int host_action_code = 0;
    std::string host_action_error;
    uint64_t host_action_updates = 0;
    // OS login (protocol v39): the viewer can type the host's OS password at
    // its logon or lock screen. `os_login_supported` mirrors input plus the
    // OS-login permission; `os_login_code` is the newest OsLoginCode (0 = Ok),
    // with its reason in `os_login_error` and a counter that pairs one answer
    // with one poll. The password itself never enters the status.
    bool os_login_supported = false;
    int os_login_code = 0;
    std::string os_login_error;
    uint64_t os_login_updates = 0;
    // Windows session select (protocol v40). The viewer asks for the list on
    // demand; `sessions` is the newest answer, `session_list_code` its
    // SessionListCode (0 = Ok) and `session_list_updates` pairs an answer with
    // one poll. A switch is answered for `session_select_id` with
    // `session_select_code` (0 = Ok); an accepted switch ends this connection
    // and the reconnected viewer is served from the target session.
    bool session_select_supported = false;
    std::vector<chast::RemoteSession> sessions;
    int session_list_code = 0;
    std::string session_list_error;
    uint64_t session_list_updates = 0;
    uint32_t session_select_id = 0;
    int session_select_code = 0;
    std::string session_select_error;
    uint64_t session_select_updates = 0;
    // Session chat. Both directions are ungated once the host admits the
    // viewer. `chat_error` explains a queued line that the transport then
    // failed to send; inbound text is taken through TakeChat() so the status
    // poll never carries conversation content.
    uint64_t chat_sent = 0;
    uint64_t chat_received = 0;
    uint64_t chat_failures = 0;
    std::string chat_error;
    // What the server announced in HelloAck. `displays` is the list the UI's
    // picker shows; a single-display stream's entry is the one whose rect
    // starts at origin_x/origin_y and matches width x height. `merged_layout`
    // means the picture is the union of every listed display, so no entry
    // describes the streamed surface and per-display mode changes are off.
    std::vector<chast::DisplayDescription> displays;
    uint64_t display_topology_revision = 0;
    uint64_t display_modes_topology_revision = 0;
    bool multiple_displays = false;
    std::optional<uint32_t> focused_display;
    uint64_t display_subscription_results = 0;
    uint32_t display_subscription_request = 0;
    std::string display_subscription_error;
    std::vector<DisplayVideoStatus> display_streams;
    bool merged_layout = false;
    // Only current explicit switch answers affect these counters/errors.
    // Stale, duplicate and automatic-follow results cannot acknowledge a new
    // choice. UI completion must match the caller tag and target below.
    uint64_t display_switches = 0;
    uint64_t display_switch_failures = 0;
    std::string display_switch_error;
    // The latest completed explicit switch's caller tag, target and result.
    // Counters alone cannot distinguish a reply to an earlier menu choice.
    uint64_t display_switch_request_id = 0;
    uint16_t display_switch_index = chast::kDisplayAuto;
    int display_switch_code = 0;
    // Resolution picker. The engine asks for the streamed output's modes on
    // demand; display_modes_display says which announced index the newest
    // answer describes, display_modes_code is the host's DisplayModeCode
    // (0 = Ok) and display_modes_error its reason. display_mode_changes and
    // display_mode_failures count SetDisplayMode answers, with the host's
    // reason for the most recent refusal in display_mode_error (cleared by an
    // accepted change). Caller ids below associate completions with the UI;
    // counters remain observations, not request identities.
    std::vector<chast::DisplayModeInfo> display_modes;
    uint16_t display_modes_display = 0;
    int display_modes_code = 0;
    std::string display_modes_error;
    uint64_t display_mode_lists = 0;
    uint64_t display_modes_request_id = 0;
    uint64_t display_mode_changes = 0;
    uint64_t display_mode_failures = 0;
    std::string display_mode_error;
    chast::DisplayRecoveryState display_recovery;
    bool display_recovery_received = false;
    uint64_t display_mode_request_id = 0;
    uint16_t display_mode_index = 0;
    int display_mode_code = 0;
    // Automatic display following. `display_follow_flags` is what the host
    // reports in effect (chast::kDisplayFollowCursor/kDisplayFollowWindow),
    // so the menu reflects a host-initiated disable too. The code describes
    // the newest answer (0 = Ok) with its reason in display_follow_error;
    // display_follow_results counts answers, including local send failures.
    uint8_t display_follow_flags = 0;
    int display_follow_code = 0;
    std::string display_follow_error;
    uint64_t display_follow_results = 0;
    uint64_t display_follow_request_id = 0;
    // Command completion is independent of later unsolicited host state.
    uint8_t display_follow_request_flags = 0;
    int display_follow_request_code = 0;
    std::string display_follow_request_error;
    uint64_t display_follow_notifications = 0;
    // Stream preferences. `stream_quality` is the host's effective
    // StreamQuality (0 = High); the effective codec and frame rate are the
    // existing `codec`/`framerate`, which the host's StreamInfo also updates.
    // `stream_option_code` is the StreamOptionsCode of the newest answer
    // (0 = Ok) and `stream_option_error` its refusal reason; a success clears
    // it. `stream_option_results` counts answers (including local send
    // failures), so the UI can pair one answer with a poll.
    int stream_quality = 0;
    // The effective custom image quality in percent when stream_quality is
    // Custom (3), otherwise 0.
    int stream_quality_percent = 0;
    int stream_option_code = 0;
    std::string stream_option_error;
    uint64_t stream_option_results = 0;
    // Remote configuration (protocol v46). `remote_config_supported` mirrors
    // the host's announced kPermissionRemoteConfig; `remote_config_flags` is
    // the switch snapshot the host last reported (chast::kRemoteConfig*
    // bits). `remote_config_code` is the host's RemoteConfigCode of the newest
    // answer (0 = Ok) with its reason in `remote_config_error`, and
    // `remote_config_updates` counts answers (including local send failures),
    // so the UI can pair one answer with one poll.
    bool remote_config_supported = false;
    uint32_t remote_config_flags = 0;
    int remote_config_code = 0;
    std::string remote_config_error;
    uint64_t remote_config_updates = 0;
    // Viewer-side port forwarding. `port_forward_enabled` mirrors the host's
    // announced permission; every rule in `port_forward_rules` owns a local
    // listener on 127.0.0.1 and one host target. Up to
    // chast::kMaxPortForwardTargets rules run in parallel. A rule is active
    // once the host accepted its target; while the request is in flight the
    // listener is already bound (so the UI can show the port) but `active`
    // stays false. The counters are per rule.
    bool port_forward_enabled = false;
    std::vector<ViewerPortForwardRule> port_forward_rules;
    // Remote terminal (protocol v27). The viewer drives up to kMaxTerminals
    // independent consoles; `terminals` is the per-slot truth and the legacy
    // scalar fields below always describe slot 1. `terminal_supported` mirrors
    // the host's announced permission; each slot's `phase` is a TerminalPhase
    // value, `code`/`reason` are the host's TerminalCode and wording for a
    // refusal or an ending, while `error` explains a local failure such as a
    // send error or a revocation. Output bytes never travel in this struct:
    // TakeTerminalOutput() hands them over, and `bytes` counts what was
    // received. `columns`/`rows` are the size the console was opened with and
    // that the host acknowledged through the most recent resize. `updates`
    // counts phase transitions so the panel can pair an ending with the poll
    // that saw it.
    bool terminal_supported = false;
    // Protocol v42: the host keeps a console alive across disconnects and
    // hands back a service id another session can attach to. The id is 0 until
    // the host opens a persistent console and clears on the next open and when
    // the console ends, so the page knows what it could resume.
    bool terminal_persist_supported = false;
    uint32_t terminal_service_id = 0;
    TerminalPhase terminal_phase = TerminalPhase::kClosed;
    int terminal_code = 0;
    std::string terminal_reason;
    std::string terminal_error;
    uint16_t terminal_columns = 0;
    uint16_t terminal_rows = 0;
    uint64_t terminal_bytes = 0;
    uint64_t terminal_updates = 0;
    std::array<ViewerTerminalStatus, chast::kMaxTerminals> terminals;

    // Camera sharing (protocol v29). `camera_supported` mirrors the host's
    // announced permission; the viewer watches at most one camera at a time.
    // `camera_phase` is a CameraPhase value, `camera_code`/`camera_reason`
    // carry the host's CameraCode and wording for a refusal or an ending, and
    // `camera_error` explains a local failure. `camera_id` names the camera
    // the phase describes. `cameras` is the newest list; the ids are only
    // valid until the next answer, which is why `camera_list_updates` counts
    // answers. `camera_width`/`camera_height` are the encoded surface size
    // (16-aligned, so a camera whose height is not a multiple of 16 shows a
    // thin black band) and `camera_frames` counts decoded pictures.
    bool camera_supported = false;
    CameraPhase camera_phase = CameraPhase::kIdle;
    int camera_code = 0;
    std::string camera_reason;
    std::string camera_error;
    uint16_t camera_id = 0;
    std::vector<chast::CameraDescription> cameras;
    uint64_t camera_list_updates = 0;
    uint32_t camera_width = 0;
    uint32_t camera_height = 0;
    uint64_t camera_frames = 0;
    std::string camera_decoder;
    uint64_t camera_updates = 0;

    // Viewer-side recording. Nothing here crosses the wire: the viewer muxes
    // the host's already-encoded stream to a local MP4. `recording` is true
    // while a muxer is writing; the counters mirror the command-line tool,
    // `record_segments` counts every file opened (a picture-size change rolls
    // into a new one), `record_path` is the newest file and `record_error`
    // explains why recording stopped or never started.
    bool recording = false;
    uint64_t record_samples = 0;
    uint64_t record_keyframes = 0;
    uint64_t record_skipped = 0;
    uint32_t record_segments = 0;
    std::string record_path;
    std::string record_error;

    // Viewer-side screenshots. Nothing crosses the wire: the engine reads the
    // newest decoded picture back from the GPU and writes a PNG on this
    // machine. `screenshot_updates` counts finished attempts (success or
    // failure), `screenshot_path` is the file the last successful one wrote
    // and `screenshot_error` explains the last failure.
    uint64_t screenshot_updates = 0;
    std::string screenshot_path;
    std::string screenshot_error;
};

class ViewerEngine {
public:
    using AudioPlayerFactory = std::function<std::unique_ptr<chast::IAudioPlayer>(
        const chast::AudioPlayerConfig&, std::string*)>;
    using MicrophoneCaptureFactory = std::function<std::unique_ptr<chast::IMicrophoneCapture>(
        const chast::MicrophoneCaptureConfig&, std::string*)>;

    // `sink` publishes the desktop picture; `camera_sink`, when present,
    // publishes the shared camera. The camera decodes on its own sink because
    // it is an independent stream with its own size and timeline, and both
    // sinks may render at the same time.
    explicit ViewerEngine(FrameSink* sink, FrameSink* camera_sink = nullptr,
                          DisplayVideoReceiver::DecoderFactory decoder_factory = chast::create_decoder,
                          AudioPlayerFactory audio_player_factory = {},
                          MicrophoneCaptureFactory microphone_capture_factory = {});
    ~ViewerEngine();

    ViewerEngine(const ViewerEngine&) = delete;
    ViewerEngine& operator=(const ViewerEngine&) = delete;

    // Starts a session thread, asking the server for `display` (an index into
    // its announced list, or kDisplayAuto). The server must present the
    // certificate whose SHA-256 is `pinned_fingerprint`; `allow_unverified`
    // skips that check and is only for the first contact, whose fingerprint
    // the caller then stores. `access_token` is sent in Hello and is empty for
    // servers that do not gate access. `password` and `totp` answer an
    // interactive host's challenges; `device_identity` lets the host recognize
    // this viewer and skip two-factor, and `trust_device` asks it to remember
    // the key after a successful sign-in. `transport` selects UDP or the
    // TCP/WebSocket fallback; `carrier_host`/`carrier_port` name the fallback
    // endpoint (empty host means `host`, port 0 means `port + 1`).
    // `carrier_host_id`/`carrier_token` select a host on a shared carrier; they
    // stay empty for a per-host relay port. Fails when one is already running;
    // call Stop() first to switch targets or displays.
    //
    // `file_transfer_only` asks the host for a session without a screen
    // stream (protocol v32). The host answers through
    // ViewerStatus::files_only; a host that lacks file transfer refuses the
    // Hello, so `display` and the sink are not used. `session_mode` (v41)
    // selects Terminal, Camera or PortForward instead; it takes precedence
    // over the bool, and those sessions also need neither display nor sink.
    bool Start(const std::string& host, uint16_t port, uint16_t display,
               std::string pinned_fingerprint = {},
               bool allow_unverified = false,
               std::string access_token = {}, std::string password = {},
               std::string totp = {},
               std::shared_ptr<chast::DeviceIdentity> device_identity = {},
               bool trust_device = false,
               ViewerTransport transport = ViewerTransport::kAuto,
               std::string carrier_host = {}, uint16_t carrier_port = 0,
               std::string carrier_host_id = {}, std::string carrier_token = {},
               bool file_transfer_only = false,
               chast::SessionMode session_mode = chast::SessionMode::Desktop,
               std::vector<uint8_t> access_ticket = {},
               std::vector<uint8_t> access_ticket_seed = {},
               bool sync_init_clipboard = false);
    // Queues a freshly issued access ticket for the running managed session.
    // The session thread sends it as TicketRenew and moves the host's lease to
    // the new expiry; the caller keeps fetching tickets on its own timer. The
    // newest ticket wins when several are queued. False when no session is
    // running or the ticket is not a signed envelope.
    bool RenewAccessTicket(std::vector<uint8_t> signed_ticket);
    // Requests the session to end and waits for the worker to tear down the
    // QUIC connection. Safe to call when no session is running.
    void Stop();

    // Queues one input event for the session thread, which owns the QUIC
    // session and sends events in order. Returns false when input is not
    // enabled by the server yet, no session is running, or the queue is full.
    bool SendInput(const chast::InputEvent& event);
    // Queues a request to lift everything the host still holds. Ordered with
    // the events above, so releases the UI already sent land first.
    bool ReleaseInput();
    // Queues a mid-session switch to another announced display. Returns false
    // when no desktop session is streaming, or no such display is in the
    // announced list. ViewerStatus echoes the caller's request_id and target
    // with its result code; only the latest explicit choice completes. The
    // engine assigns a separate wire sequence. The new geometry travels
    // in the StreamInfo the host sends after an accepted switch.
    bool SwitchDisplay(uint16_t display, uint64_t request_id = 0, std::optional<uint64_t> topology_revision = std::nullopt);
    bool CaptureDisplays(chast::CaptureDisplaysRequest request, std::optional<uint64_t> topology_revision = std::nullopt);
    bool BindDisplay(uint32_t stream_id, std::shared_ptr<FrameSink> sink);
    bool FocusDisplay(uint32_t stream_id);
    bool TakeDisplayCursor(chast::DisplayCursorUpdate& update);
    // Asks the host for the modes of one announced display. Returns false
    // when no session is streaming or the display is not in the announced
    // list. The answer arrives through ViewerStatus::display_modes, which
    // pairs it with display_modes_display/display_modes_code; listing needs
    // no input permission.
    bool RequestDisplayModes(uint16_t display, uint64_t request_id = 0, std::optional<uint64_t> topology_revision = std::nullopt);
    // Queues a mode change for the streamed output. Returns false when no
    // session is streaming, the host did not grant input, or the display is
    // not in the announced list. The answer arrives through
    // display_mode_changes/display_mode_failures; an accepted change is
    // followed by a StreamInfo with the new source size. One request is kept:
    // a newer one replaces an unsent one.
    bool SetDisplayMode(uint16_t display, uint16_t width, uint16_t height,
                         uint16_t refresh_hz, uint64_t request_id = 0, std::optional<uint64_t> topology_revision = std::nullopt);
    // Queues the automatic follow modes: move the host's capture to whichever
    // output holds its pointer and/or foreground window. Returns false when
    // no session is streaming or the host did not grant input. One request is
    // kept, so two quick toggles send only the final state. The host answers
    // through display_follow_flags/display_follow_code, which the menu reads;
    // a merged stream is refused because it already shows every display.
    bool SetDisplayFollow(bool cursor, bool window, uint64_t request_id = 0);
    // Queues the viewer pointer position drawn on the host desktop ("show my
    // cursor"). Returns false when no session is streaming. No input
    // permission is required: the hint is draw-only and never injected. Only
    // the newest position is kept, so a fast pointer does not build a backlog;
    // visible=false hides the host-side pointer. `pressed` marks the click edge
    // (the pointer-down moment), which the host overlay draws as a ripple; it
    // is not a held-button state.
    bool ShowCursor(int32_t x, int32_t y, bool visible, bool pressed = false);
    // Queues one temporary freehand annotation message. Messages preserve
    // stroke order and are never coalesced; the drawer batches points before
    // calling this. Draw-only, so remote input permission is not required.
    // Returns false when no session is streaming, the message is malformed, or
    // the bounded pending queue is full.
    bool SendAnnotation(chast::AnnotationMessage annotation);
    // Queues stream preferences: encoder choice, frame-rate cap and quality
    // preset. Returns false when no session is running or a value is outside
    // its wire range. Accepted as soon as the session starts, before the first
    // frame, so a page can re-apply its choices right after Start(). One
    // request is kept: a newer one replaces an unsent one. The host answers
    // through ViewerStatus::stream_option_code, and reports the values it
    // actually runs in codec/framerate/stream_quality (so a refusal also
    // returns the menus to reality). No input permission is required.
    bool SetStreamOptions(chast::StreamCodecPreference codec, uint16_t max_fps,
                          chast::StreamQuality quality, chast::VideoChroma chroma = chast::VideoChroma::Yuv420,
                          uint8_t quality_percent = 0);
    // Pauses or resumes the native rich-clipboard bridge. While paused neither
    // direction touches the local clipboard; resuming starts from a fresh
    // baseline, so whatever changed in between is not flushed to the host.
    // The host's own clipboard permission is applied on top of this.
    void SetClipboardSync(bool enabled);
    // Test hook for rich clipboard reads (text, HTML, RTF and images).
    // Install before Start to keep file-copy probes off the real clipboard.
    // Unset uses the Windows backend. False means failure; true with empty
    // output means a confirmed empty clipboard. Callbacks own captured state.
    void SetClipboardSource(std::function<bool(chast::ClipboardContent&)> source);
    void SetClipboardSink(std::function<bool(const chast::ClipboardContent&)> sink);
    // Test hook: when set, a clipboard file list lands in this callback with
    // the staged absolute paths instead of the Windows clipboard. The loopback
    // probe uses it so an automated run never disturbs the operator's
    // clipboard; returning false reports a failed write.
    void SetClipboardFileSink(
        std::function<bool(const std::vector<std::string>&)> sink);
    // Captures the native virtual-file offer before a paste reads its bytes.
    // Takes precedence over the legacy staged-file sink. Install before Start.
    void SetClipboardVirtualSink(
        std::function<bool(std::shared_ptr<chast::ClipboardVirtualFiles>)> sink);
    // Test hook for the reverse direction: when set, this callback supplies the
    // local file list (the CF_HDROP items) the viewer announces to the host.
    // Unset reads the Windows clipboard; the loopback probe uses it so an
    // automated run never touches the operator's clipboard.
    void SetClipboardFileSource(
        std::function<bool(std::vector<std::string>&)> source);
    // Test hook: selects the local root for ordinary downloads and clipboard
    // file staging. Empty restores the normal Downloads\chast location. The
    // path must be absolute and may only change while no session is running;
    // the current session keeps the value it captured at Start().
    bool SetFileReceiveDirectoryForTesting(std::string directory);
    // Queues local paths for upload (viewer -> host). Folders are expanded
    // into their regular files, preserving the folder as the first relative
    // directory component. `relative_prefix` names the directory below the
    // host's receive root the files should land in (the folder being browsed);
    // it is empty for the root. Returns false when the session is not
    // streaming, the host did not grant file transfer, or no path was usable.
    // Hashing and folder walks run on the file worker; progress arrives through
    // ViewerStatus::file_phase and the queue counters.
    bool SendFiles(const std::vector<std::string>& paths,
                   std::string relative_prefix = {});

    // Drops every ordinary viewer-to-host upload still queued or in flight and
    // asks the host to cancel the active transfer. Clipboard uploads belong to
    // the clipboard permission and are kept. Safe from any thread; the session
    // thread performs the purge on its next pass.
    void CancelUploads();

    // Asks the host to list one directory below its shared receive root.
    // `directory` is a '/'-separated relative path; empty lists the root.
    // A nonempty cursor continues after the last returned page. Only the
    // newest manual browse request may replace the UI's current answer.
    // `show_hidden` keeps entries the host marked hidden. Returns false when
    // no session is streaming, the host did not grant file transfer, or the
    // request queue is full. The newest answer is taken through
    // TakeFileList(); counters and the last refusal arrive in
    // ViewerStatus::file_list_*.
    bool RequestFileList(std::string directory, std::string cursor = {},
                         bool show_hidden = false);
    // Asks the host to send one regular file from the shared root. The host
    // answers through ViewerStatus::file_download_*; on Ok the offer then
    // arrives like any host download and lands in the viewer's receive
    // directory, with progress in download_*.
    bool RequestFileDownload(std::string path);
    // Stops the single-file download in progress: the host is told the
    // transfer is cancelled and the partial file is removed. Folder-walk and
    // clipboard transfers keep running because they have their own cancel
    // paths. Safe to call when nothing is downloading.
    void CancelDownload();
    // The operator's answer to a same-name conflict (ViewerStatus::
    // file_conflict_pending). Matches RustDesk's prompt: Skip keeps the
    // existing entry, Overwrite replaces it, Cancel ends the queue (and a
    // running folder walk). `remember` keeps Skip or Overwrite for the rest of
    // the queue and has no effect on Cancel. Returns false when no conflict is
    // waiting for an answer.
    bool AnswerFileConflict(chast::FileConflictDecision decision, bool remember = false);
    // One listing the host sent, tagged with the directory it was requested
    // for (the host echoes no path, so the engine remembers the request).
    struct FileListAnswer {
        std::string directory;
        std::string cursor;
        bool show_hidden = false;
        chast::FileListResult result;
    };
    // Copies the newest listing the host sent, once per answer. Returns false
    // when nothing new arrived.
    bool TakeFileList(FileListAnswer& answer);
    // One finished transfer for the viewer's audit. The session thread queues
    // these so a poll that missed the moment still reports every file;
    // TakeCompletedFiles() drains the queue. `upload` is true for a
    // viewer-to-host transfer and false for a host download; `detail`
    // explains a failure and is empty on success. Clipboard staging stays out,
    // matching what the host itself audits.
    struct CompletedFile {
        bool upload = true;
        std::string name;
        uint64_t size = 0;
        bool success = false;
        std::string detail;
        int64_t occurred_at_ms = 0;
    };
    // Moves the finished files queued since the last call into `files` and
    // clears the queue. Returns false when nothing finished. A session that is
    // not polled keeps its newest events only; the oldest are dropped first.
    bool TakeCompletedFiles(std::vector<CompletedFile>& files);
    // Asks the host to create a folder, rename one entry or remove one below
    // its shared receive root. `path` is the '/'-separated relative path of
    // the entry (for MakeDirectory, the folder to create); `new_name` is one
    // path component and is only used by Rename. Returns false when no session
    // is streaming, the host did not grant file transfer, an argument is
    // invalid, or the request queue is full. The answer arrives through
    // ViewerStatus::file_op_*; the page reloads the listing after it.
    bool RequestFileOperation(chast::FileOperation op, std::string path,
                              std::string new_name = {});
    // One entry of a batch download: `path` is the '/'-separated relative
    // path and `directory` says whether the walk must list it recursively.
    struct DownloadRoot {
        std::string path;
        bool directory = false;
    };
    // Downloads several browsed entries into the viewer's receive directory in
    // one walk: folders mirror below their own names, files land at the top of
    // the receive directory. Roots are walked in order with ordinary list and
    // download requests, one transfer at a time, and the page's newest listing
    // stays untouched. Returns false when no session is streaming, the host
    // did not grant file transfer, the list is empty or holds an invalid path,
    // or a walk is already running. Progress arrives in
    // ViewerStatus::folder_download_* with folder_download_roots saying how
    // many entries were selected. `show_hidden` walks the same view the
    // browser lists, hidden entries included or not.
    bool RequestBatchDownload(std::vector<DownloadRoot> roots, bool show_hidden = false);
    // Downloads one browsed folder and everything below it into the viewer's
    // receive directory, mirroring the remote tree below the folder's name.
    // The walk sends ordinary list and download requests in browse order, one
    // transfer at a time, and keeps the page's newest listing untouched.
    // Returns false when no session is streaming, the host did not grant file
    // transfer, `path` is empty or invalid, or a walk is already running.
    // Progress arrives in ViewerStatus::folder_download_*.
    bool RequestDirectoryDownload(std::string path, bool show_hidden = false);
    // Stops the running walk; the transfer in flight is aborted and its partial
    // file removed. The outcome is published as cancelled.
    void CancelDirectoryDownload();

    // Binds a viewer-side port-forward listener on 127.0.0.1:local_port (0
    // picks a free port) and asks the host to relay it to
    // remote_host:remote_port. Returns the rule id (nonzero) that names the
    // rule in ViewerStatus::port_forward_rules, or 0 when no session is
    // streaming, the host did not grant kPermissionPortForward, or the
    // arguments are invalid (an empty host or a zero remote port). The
    // listener is applied by the session thread within one poll. Up to
    // chast::kMaxPortForwardTargets rules run at once; starting more leaves
    // each extra rule in the list with an error.
    uint32_t StartPortForward(uint16_t local_port, const std::string& remote_host,
                              uint16_t remote_port);
    // Stops one rule's listener and every relayed connection, and tells the
    // host to drop the target. Safe when the id is unknown or already stopped.
    void StopPortForward(uint32_t rule_id);

    // Copies the newest pointer state the host sent, once per received update.
    // The sprite is only attached to the update that introduced a shape, so a
    // caller caches it by `shape_id`. Returns false when nothing new arrived.
    bool TakeCursor(chast::CursorUpdate& update);

    // Asks the host to send a cursor sprite again (v73) when this viewer's
    // cache no longer holds it. `stream_id` names a subscribed display; the
    // default selects the focused stream. Only the newest request is kept and
    // repeats of the same stream and shape are throttled to one per second.
    // Returns false when no session is streaming or the request is throttled.
    bool RequestCursorShape(uint64_t shape_id,
                            uint32_t stream_id = chast::kCursorCurrentStream);

    // Mutes or unmutes system sound. Safe from the UI thread; the session
    // thread applies it to the render session, including the next player
    // after a local endpoint failure. Requires a live session with announced
    // audio; stopping/ended sessions reject stale changes.
    bool SetAudioMuted(bool mute);

    // Starts or stops a local, lossless recording of the received stream. The
    // host is never told and nothing is uploaded. `directory` is used when the
    // recording starts (empty means the user's Videos folder); `base_path`, if
    // supplied, is the reserved first segment path. Later segments roll from
    // that path when the picture size
    // changes. Recording begins on the next key frame, so a switch that finds
    // no key frame yet keeps waiting. Returns false when no session is
    // streaming. Progress and failures arrive through ViewerStatus::recording
    // / record_path / record_error.
    bool SetRecording(bool enabled, std::string directory = {},
                      std::string base_path = {});

    // Queues a screenshot of the current remote picture. The session thread
    // reads the newest decoded frame back from the GPU and writes a PNG into
    // `directory` (empty means %USERPROFILE%\Pictures\chast) with a timestamped
    // name. Returns false when no picture stream is running or the session is
    // file-transfer-only. The outcome arrives through
    // ViewerStatus::screenshot_updates/path/error; a newer request replaces one
    // that has not run yet.
    bool SaveScreenshot(std::string directory = {});

    // Turns the microphone uplink on or off. Opening the capture device and
    // the CMIC stream happens on the session thread; switching off stops them
    // and ends the stream on the next poll. Enabling requires a live,
    // authorized session; disabling is always safe and idempotent. Cancelled
    // initialization cannot start, even after a subsequent explicit enable.
    bool SetMicrophone(bool enabled);
    // Starts or ends a voice call with the host microphone. The answer, the
    // decoded Opus packets and a host-initiated close arrive through
    // ViewerStatus::voice_*. Enabling requires a live, authorized session;
    // disabling is always safe and idempotent.
    bool SetVoiceCall(bool enabled);
    // Pins the capture endpoint. Empty follows the default communications
    // device. An open capture is reopened on the new id within one poll; the
    // choice is kept for later switches. Returns false when no session is
    // running.
    bool SelectMicrophone(std::string device_id);

    // Pins the playback endpoint. Empty follows the default output. A live
    // player is rebuilt on the next poll with the same decoder and clock
    // offset; an id that cannot be opened falls back to the default and
    // explains itself in audio_error. A new selection retries a failed local
    // player, including the same device id. Superseded factories cannot start.
    // Returns false when no session is running or it is stopping.
    bool SelectAudioOutput(std::string device_id);
    // Switches microphone echo cancellation and noise suppression. The
    // capture reopens on the next poll (only when it is running), and the
    // choices are kept for later sessions. Omitted choices are preserved, so
    // independent windows can update different switches without lost updates.
    // Returns false for an empty update or when no session is running.
    bool SetAudioProcessing(std::optional<bool> echo_cancellation,
                            std::optional<bool> noise_suppression);

    // Queues a request to hide (true) or restore (false) the host's physical
    // display. Returns false when no session is streaming or the host did not
    // grant kPermissionPrivacyMode. Only the newest request is kept; the answer
    // arrives through ViewerStatus::privacy_enabled/privacy_code/privacy_error.
    bool SetPrivacyMode(bool enabled);
    // Queues one display-management request (protocol v47). Query and Restore
    // are always allowed while streaming; SetCount and ToggleOutput need
    // kPermissionPrivacyMode plus input control, because they change what the
    // host's operator sees. Returns false when the session is not streaming,
    // is file-only, the permission is missing, or an earlier request is still
    // unanswered. The host answers through
    // ViewerStatus::display_control/display_control_updates.
    bool ControlDisplays(chast::DisplayControlAction action, uint8_t value,
                         uint32_t target = 0);
    // Queues one Ctrl+Alt+Del request. Returns false when no session is
    // streaming or the host did not grant input control. The answer arrives
    // through ViewerStatus::sas_code/sas_error/sas_updates; a newer request
    // replaces one that has not been sent yet.
    bool SendSas();
    // Queues one host-control action. Restart needs kPermissionRestart, lock
    // needs input control, and block input needs both input and
    // kPermissionBlockInput. Returns false when the session is not streaming
    // or the matching permission is missing. The answer arrives through
    // ViewerStatus::host_action_*; a newer request replaces an unsent one.
    bool RequestHostAction(chast::HostAction action, bool block_input = false);

    // Queues the OS password to type on the host's logon or lock screen.
    // Returns false when the session is not streaming, the permission pair is
    // missing, or the password is empty, too long or contains a control
    // character. A newer queued password replaces an unsent one; the answer
    // arrives through ViewerStatus::os_login_*.
    bool RequestOsLogin(const std::string& password);

    // Queues a request for the host's active Windows sessions. Returns false
    // when the session is not streaming or the host did not grant
    // kPermissionSessionSelect. The answer arrives through
    // ViewerStatus::sessions/session_list_code/session_list_error, and
    // session_list_updates pairs one answer with one poll.
    bool RequestSessionList();
    bool RequestElevation();
    // Queues a switch to the given Windows session. Returns false when the
    // session is not streaming, the permission is missing or the id is out of
    // range. The answer arrives through ViewerStatus::session_select_*; an
    // accepted switch ends this connection, so the caller reconnects and is
    // served from the target session.
    bool RequestSessionSelect(uint32_t session_id);

    // Queues a remote-configuration request. `keys` selects the switches to
    // change (chast::kRemoteConfig* bits) and `values` their new state; zero
    // `keys` asks the host to report the current snapshot. Returns false when
    // the session is not streaming, the host did not grant
    // kPermissionRemoteConfig, or a bit outside chast::kRemoteConfigAll is
    // set. The answer arrives through ViewerStatus::remote_config_*; a newer
    // request replaces one that has not been sent yet.
    bool RequestRemoteConfig(uint32_t keys, uint32_t values);

    // Queues one UTF-8 chat line for the host. Returns false for empty or
    // oversized text, when no session is streaming, or when the outgoing queue
    // is full. Host lines are popped one at a time through TakeChat().
    bool SendChat(const std::string& text);
    // Pops the oldest line the host sent. Returns false when none is waiting.
    bool TakeChat(std::string& text);
    // Queues one block of composed text for the host to type as Unicode.
    // Returns false for empty or oversized text, when no session is streaming,
    // when the host did not grant input control, or when the queue is full.
    bool SendText(const std::string& text);

    // Opens one of the session's remote consoles at the given character size.
    // `terminal_id` selects the slot (1..kMaxTerminals); each slot is an
    // independent console with its own command stream and output queue.
    // Returns false when no session is streaming, the host did not grant
    // kPermissionTerminal, the id is out of range, the size is outside
    // 1..500 x 1..200, or that slot already has a console open (or being
    // requested, or whose last output the panel has not drained). A non-zero
    // `service_id` asks to resume a console the host kept after an earlier
    // disconnect and requires the host to have announced terminal persistence;
    // the id shows up in the slot's service_id once the host has answered. The
    // round trip and the host's answer arrive through ViewerStatus::terminals.
    bool OpenTerminal(uint16_t columns, uint16_t rows, uint32_t terminal_id = 1,
                      uint32_t service_id = 0);
    // Queues raw console input: printable text as UTF-8 and control sequences
    // as bytes (for example "\x03" for Ctrl+C). Returns false when that slot
    // has no open console or its queue's 256 KiB bound is reached. Each slot
    // has its own bound, so a stuck tab cannot swallow the other's budget.
    bool SendTerminalInput(const std::string& bytes, uint32_t terminal_id = 1);
    // Queues a console resize. Returns false when that slot has no console or
    // the size is out of range. The host applies it best effort; the
    // acknowledged size shows up in the slot's columns/rows.
    bool ResizeTerminal(uint16_t columns, uint16_t rows, uint32_t terminal_id = 1);
    // Ends one console. The host closes the shell; output that was already in
    // flight is still queued for TakeTerminalOutput() until it reports ended.
    // Other slots are untouched.
    void CloseTerminal(uint32_t terminal_id = 1);
    // Pops the oldest output of one console. `ended` reports that the console
    // is over and this was its last buffered piece; the phase in the status
    // stays terminal until the panel takes the bytes. Returns false when
    // nothing is waiting, with `ended` still telling whether the console
    // finished.
    bool TakeTerminalOutput(std::vector<uint8_t>& data, bool& ended,
                            uint32_t terminal_id = 1);

    // Asks the host to enumerate its cameras. Returns false when no session is
    // streaming, the host did not grant kPermissionCamera, or a camera is
    // starting or running. The answer (possibly a refusal) arrives through
    // camera_phase/camera_code/camera_reason and the list in `cameras`.
    bool RequestCameraList();
    // Asks the host to open one listed camera. Returns false when no session
    // is streaming, the host did not grant kPermissionCamera, `camera_id` is
    // not in the newest list, or another camera is still starting or running.
    // The answer arrives through camera_phase/camera_code; a refusal carries
    // the host's reason and a success is followed by decoded pictures on the
    // camera sink.
    bool StartCamera(uint16_t camera_id);
    // Stops the running camera (or cancels one that is still starting). Safe
    // to call when nothing is running. The panel's own close moves the phase
    // immediately; the host stops sending after it sees the stop.
    void StopCamera();

    ViewerStatus Snapshot() const;

private:
    void Run(std::string host, uint16_t port, uint16_t display,
             std::string pinned_fingerprint, bool allow_unverified,
             std::string access_token, std::string password, std::string totp,
             bool trust_device, ViewerTransport transport,
             std::string carrier_host, uint16_t carrier_port,
             std::string carrier_host_id, std::string carrier_token,
             std::string audit_ref, bool file_transfer_only,
             chast::SessionMode session_mode, std::vector<uint8_t> access_ticket,
             std::vector<uint8_t> access_ticket_seed, bool sync_init_clipboard);
    void SetState(ViewerState state, std::string error = {});
    // Expands dropped folders and hashes queued uploads on its own thread, so
    // a multi-gigabyte read never stalls the session's receive loop.
    void FileWorker();
    struct PendingUploadRoot {
        std::string path;
        std::string prefix;
    };
    void ExpandUploadRoot(const PendingUploadRoot& root, uint64_t epoch);
    bool EnqueueUpload(const std::string& path, std::string relative_path, uint64_t epoch,
                       bool clipboard = false, bool directory = false);
    void EnqueueUploadFailure(std::string name, std::string relative_path, std::string error,
                              uint64_t epoch, bool directory = false);
    bool HasHashableUploadLocked() const;
    // Shared validation and queueing for RequestBatchDownload and
    // RequestDirectoryDownload. `batch` tells the page which wording to use.
    bool QueueDownload(std::vector<DownloadRoot> roots, bool batch, bool show_hidden);
    // Applies the newest screenshot request. Runs on the session thread: it
    // first asks the host for its pre-encode frame and saves that PNG, and
    // only falls back to `fallback` (the locally rendered sink) when the host
    // refuses, fails or does not answer in time. `fallback` receives the
    // directory the UI asked for.
    void ProcessScreenshot(chast::QuicSession* session,
                           const std::function<void(const std::string&)>& fallback);
    void SaveScreenshotFromSink(FrameSink* sink, const std::string& directory);

    FrameSink* sink_;
    // The camera picture goes to its own Flutter texture; null means no
    // camera can be started (the command-line tools only display the desktop).
    FrameSink* camera_sink_;
    DisplayVideoReceiver::DecoderFactory decoder_factory_;
    AudioPlayerFactory audio_player_factory_;
    MicrophoneCaptureFactory microphone_capture_factory_;
    // Kept alive for the whole session because QuicClientConfig borrows it.
    std::shared_ptr<chast::DeviceIdentity> device_identity_;
    mutable std::mutex mutex_;
    ViewerStatus status_;
    std::atomic<uint32_t> pending_elevation_{0};
    uint32_t next_elevation_id_ = 0; // guarded by mutex_
    std::chrono::steady_clock::time_point started_at_;
    std::thread thread_;
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};
    // Tickets fetched by the UI cross to the session thread here; the QUIC
    // client is single-threaded, so only Run may send them.
    std::mutex ticket_mutex_;
    std::optional<std::vector<uint8_t>> pending_ticket_renew_;
    // Survives reconnects: the speaker stays off until the user turns it on.
    std::atomic<bool> audio_muted_{false};
    // The microphone switch only crosses as a flag; the session thread owns
    // the capture thread and the CMIC stream. Every session starts off, and a
    // missing permission clears the flag rather than leaving it queued.
    std::atomic<bool> microphone_wanted_{false};
    std::atomic<bool> voice_wanted_{false};
    // Guarded by mutex_. Off/on must invalidate an in-flight device factory,
    // not merely leave the same final wanted flag for the old request.
    uint64_t microphone_request_generation_ = 0;
    uint64_t voice_request_generation_ = 0;
    mutable std::mutex microphone_mutex_;
    std::string microphone_device_id_;
    // The playback choice survives reconnects, like the microphone device.
    mutable std::mutex audio_output_mutex_;
    std::string audio_output_device_id_;
    // Every explicit selection, including a retry of the same failed device.
    uint64_t audio_output_generation_ = 0; // guarded by audio_output_mutex_
    static constexpr uint8_t kMicrophoneAec = 1;
    static constexpr uint8_t kMicrophoneNoise = 2;
    // Writers merge under mutex_ with status_; the capture thread reads one
    // coherent configuration without holding that mutex while opening devices.
    std::atomic<uint8_t> microphone_processing_{kMicrophoneAec | kMicrophoneNoise};

    // Viewer-side recording. The switch crosses to the session thread, which
    // owns the muxer; the directory and optional reserved base path are read
    // when a file starts, so changes never interrupt one in flight.
    std::atomic<bool> record_wanted_{false};
    // The muxer can only open its first segment on a key frame, and an idle
    // host sends one only when asked; enabling recording sets this flag so the
    // session thread requests an IDR instead of waiting for the next GOP.
    std::atomic<bool> keyframe_wanted_{false};
    mutable std::mutex record_mutex_;
    std::string record_dir_;
    std::string record_base_path_;
    std::optional<uint32_t> record_stream_;
    std::optional<uint32_t> pending_record_keyframe_;

    // Newest screenshot request; the session thread consumes it after asking
    // the host for its raw frame. A slot rather than a queue keeps a burst of
    // taps from turning into a burst of full-resolution transfers.
    mutable std::mutex screenshot_mutex_;
    std::optional<std::string> pending_screenshot_;
    std::optional<uint32_t> pending_screenshot_stream_;
    bool pending_screenshot_sent_ = false;
    // A newer tap arrived while the host answer was in flight: drop that
    // answer and ask again, so the saved picture belongs to the newest target.
    bool pending_screenshot_restart_ = false;
    std::chrono::steady_clock::time_point pending_screenshot_deadline_{};

    // Newest privacy request, for the same reason as the display switch: the
    // operator wants the state they picked last, not a replay of every toggle.
    mutable std::mutex privacy_mutex_;
    // Display management shares the privacy mutex: both are stateful host
    // controls whose newest request wins, and a session reset clears them
    // together. An engaged default is a Query, so every session asks once.
    std::optional<chast::DisplayControlRequest> pending_display_control_;
    std::optional<bool> pending_privacy_;
    // SAS is an action, not a state: one pending request is enough, and a
    // second tap replaces an unsent one instead of queueing a burst.
    std::atomic<bool> pending_sas_{false};
    // Host-control requests are actions too; the newest one wins.
    mutable std::mutex host_action_mutex_;
    std::optional<chast::HostControlRequest> pending_host_action_;
    // One queued OS password at a time. The slot is cleared when the session
    // ends and right after the request leaves the queue.
    mutable std::mutex os_login_mutex_;
    std::optional<std::string> pending_os_login_;
    // Session list/select requests: one list refresh and the newest switch
    // target. Both slots are cleared when the session ends, so a request can
    // never fire into the next host.
    mutable std::mutex session_mutex_;
    bool pending_session_list_ = false;
    std::optional<uint32_t> pending_session_select_;
    // One cursor sprite re-request at a time, throttled per stream and shape.
    std::optional<std::pair<uint32_t, uint64_t>> pending_cursor_shape_;
    uint32_t cursor_request_stream_ = 0;
    uint64_t cursor_request_shape_ = 0;
    bool cursor_request_valid_ = false;
    std::chrono::steady_clock::time_point cursor_request_at_{};

    // Port-forward commands cross to the session thread here. The queue keeps
    // order between starts and stops, so a stop cannot overtake the start it
    // refers to. Ids are allocated under this mutex when a start is queued.
    struct PortForwardCommand {
        enum class Kind { Start, Stop };
        Kind kind = Kind::Start;
        uint32_t rule_id = 0;
        uint16_t local_port = 0;
        std::string remote_host;
        uint16_t remote_port = 0;
    };
    mutable std::mutex port_forward_mutex_;
    std::deque<PortForwardCommand> pending_port_forward_;
    uint32_t next_port_forward_id_ = 1;

    // Chat crosses in both directions. The outgoing queue is bounded and
    // cleared when a session starts; the session thread appends host lines for
    // the UI to pop, dropping the newest when the UI falls too far behind.
    mutable std::mutex chat_mutex_;
    std::deque<std::string> pending_chat_;
    std::deque<std::string> received_chat_;

    // Each remote console crosses in both directions on its own slot.
    // Commands keep their order: typing, resizes and the close must reach the
    // host in the order they happened. `slot` and `generation` say which life
    // of which console a queued command belongs to, so a command left over
    // from a closed panel can never act on its replacement. Input is bounded
    // per slot by the same high water the host applies to the uplink; output
    // is handed to the UI in pieces, and the session thread stops pulling for
    // a slot when the UI falls behind so the transport's flow control pauses
    // that console instead of dropping bytes. One tab's backpressure never
    // stalls the other.
    struct TerminalCommand {
        enum class Kind {
            kOpen,
            kInput,
            kResize,
            kClose,
        };
        Kind kind = Kind::kOpen;
        uint32_t slot = 0;
        uint64_t generation = 0;
        std::string bytes;
        uint16_t columns = 0;
        uint16_t rows = 0;
        // Persist/attach flags and the service id to resume for kOpen; both
        // stay zero for the other commands, which act on the console the
        // session loop currently has open for this slot.
        uint8_t flags = 0;
        uint32_t service_id = 0;
    };
    struct TerminalChannel {
        uint64_t generation = 0;
        ViewerTerminalStatus status;
        std::deque<std::vector<uint8_t>> output;
        size_t output_bytes = 0;
        size_t pending_bytes = 0;
        bool ended = true;
    };
    mutable std::mutex terminal_mutex_;
    std::deque<TerminalCommand> pending_terminal_;
    std::array<TerminalChannel, chast::kMaxTerminals> terminals_;

    // Camera requests cross here in order: a stop that follows a start must
    // reach the host after it, and a list answer is only useful to the panel
    // that asked for it. A stop drops commands that were never sent, so a
    // closed panel cannot leave a camera opening behind.
    struct CameraCommand {
        enum class Kind {
            kList,
            kStart,
            kStop,
        };
        Kind kind = Kind::kList;
        uint16_t camera_id = 0;
    };
    mutable std::mutex camera_mutex_;
    std::deque<CameraCommand> pending_camera_;

    // Input crosses from the UI thread to the session thread here. The queue
    // is bounded: a stalled transport drops the newest events instead of
    // growing, which is the right trade for a pointer stream that is already
    // stale.
    mutable std::mutex input_mutex_;
    struct PendingInput {
        bool release = false;
        chast::InputEvent event;
        // Text commits and physical keys retain their enqueue order.
        std::string text;
    };
    std::deque<PendingInput> pending_input_;
    bool input_enabled_ = false;

    // Native clipboard I/O is serialized off the session thread. Callbacks
    // must own captured state and be installed before Start().
    std::atomic<bool> clipboard_sync_{true};
    std::atomic<uint64_t> clipboard_sync_version_{0};
    std::unique_ptr<chast::ClipboardWorker> clipboard_worker_;
    mutable std::mutex clipboard_sink_mutex_;
    std::function<bool(chast::ClipboardContent&)> clipboard_source_;
    std::function<bool(const chast::ClipboardContent&)> clipboard_sink_;
    std::function<bool(const std::vector<std::string>&)> clipboard_file_sink_;
    std::function<bool(std::shared_ptr<chast::ClipboardVirtualFiles>)> clipboard_virtual_sink_;
    std::function<bool(std::vector<std::string>&)> clipboard_file_source_;

    // Uploads wait in one queue. The session thread works on the front while
    // the file worker expands folders and hashes upcoming entries; every
    // field is read or written under file_mutex_. A terminal head is popped by
    // the session thread after its counters have been accounted for.
    struct FileUpload {
        enum class Stage {
            kQueued,
            kHashing,
            kReady,
            kOffered,
            kSending,
            kFinishing,
            kDone,
            kFailed,
        };
        Stage stage = Stage::kQueued;
        std::string path;
        std::string name;
        std::string relative_path;
        uint64_t size = 0;
        uint64_t sent = 0;
        uint64_t resume_offset = 0;
        // The local file's last-write time in Unix seconds, so the host can
        // tell an identical file from a stale one. Zero when unknown.
        uint64_t modified_time = 0;
        std::array<uint8_t, 32> digest{};
        uint32_t transfer_id = 0;
        // The upload belongs to the local clipboard (protocol v34): the host
        // stages it for CF_HDROP and the clipboard permission gates it.
        bool clipboard = false;
        // Protocol v74 metadata-only folder entry. It has no local file stream
        // and reaches kReady without hashing.
        bool directory = false;
        // The operator kept the destination's existing file; a completed
        // entry with this flag counts as skipped, not as sent or failed.
        bool skipped = false;
        std::string error;
    };
    // The single incoming download. The session thread owns the receiver;
    // the UI reads a snapshot under the same lock.
    struct FileDownload {
        enum class Stage {
            kNone,
            kReceiving,
            // The destination already holds the offered name; the host is
            // holding the offer until the operator answers.
            kConflict,
            kDone,
            kFailed,
        };
        Stage stage = Stage::kNone;
        uint32_t transfer_id = 0;
        std::string name;
        std::string path;
        uint64_t size = 0;
        uint64_t received = 0;
        std::chrono::steady_clock::time_point answer_time;
        std::unique_ptr<chast::FileReceiver> receiver;
        // Only an ordinary single-file request can be stopped here.
        bool cancellable = false;
        // Clipboard staging reuses this download slot but is not audited.
        bool clipboard = false;
        std::string error;
    };
    // A name conflict waits here for AnswerFileConflict(). `download` picks
    // the direction: an upload leaves its head in kOffered, a download keeps
    // the FileDownload slot in kConflict. Everything needed to finish the
    // accept or the skip is captured when the clash is found.
    struct PendingFileConflict {
        bool download = false;
        uint32_t transfer_id = 0;
        std::string name;
        uint64_t size = 0;
        bool identical = false;
        uint64_t existing_size = 0;
        uint64_t existing_modified_time = 0;
        // Download direction only: the receive options prepared by the offer.
        chast::FileReceiveOptions options;
        bool clipboard = false;
        bool walk = false;
    };
    struct ConflictAnswer {
        uint32_t transfer_id = 0;
        chast::FileConflictDecision decision = chast::FileConflictDecision::Skip;
        bool remember = false;
    };
    // Shared-folder browse requests cross in order: a listing, a download or
    // an operation the operator clicked after it must reach the host in that
    // order. The request ids map back to the paths they were made for so an
    // answer can name its entry. The newest listing waits here for
    // TakeFileList().
    struct BrowseCommand {
        enum class Kind {
            kList,
            kDownload,
            kOperation,
        };
        Kind kind = Kind::kList;
        uint32_t request_id = 0;
        chast::FileOperation operation = chast::FileOperation::MakeDirectory;
        std::string path;
        std::string new_name;
        std::string cursor;
        bool show_hidden = false;
    };
    // One walk of a remote folder. The session thread owns every field; the UI
    // threads only queue a request and set `cancel`, all under browse_mutex_.
    // `directories` still have to be listed, `files` pair a remote path with
    // the local folder (relative to the receive directory) it must land in.
    struct FolderDownload {
        enum class Stage {
            kIdle,
            kListing,
            kDownloading,
            kDone,
            kFailed,
            kCancelled,
        };
        Stage stage = Stage::kIdle;
        // Selected entries not started yet; `root`/`name` describe the one in
        // progress. `directories` and `files` only ever hold its work.
        std::deque<DownloadRoot> roots;
        uint32_t batch_total = 0;
        // True when the request came from the multi-select bar, including a
        // batch that holds one file.
        bool batch = false;
        std::string root;
        std::string name;
        std::string destination;
        // The listing view the walk started from; every page of the walk uses
        // it so hidden entries are included exactly when the browser shows them.
        bool show_hidden = false;
        // Directory path and continuation cursor for the next page.
        std::deque<std::pair<std::string, std::string>> directories;
        std::deque<std::pair<std::string, std::string>> files;
        // Entries announced for the root being walked; caps the walk.
        uint64_t walk_entries = 0;
        uint32_t listing_id = 0;
        std::string listing_path;
        std::string listing_cursor;
        uint32_t download_id = 0;
        std::string download_path;
        std::string download_directory;
        uint32_t transfer_id = 0;
        uint64_t files_total = 0;
        uint64_t files_done = 0;
        std::string current;
        std::string error;
        std::chrono::steady_clock::time_point retry_after;
        std::chrono::steady_clock::time_point transfer_deadline;
        bool cancel = false;
        bool finished = false;
    };
    mutable std::mutex browse_mutex_;
    std::deque<BrowseCommand> pending_browse_;
    std::map<uint32_t, std::string> browse_paths_;
    std::optional<chast::FileListRequest> latest_list_request_;
    std::optional<FileListAnswer> newest_file_list_;
    uint32_t next_browse_id_ = 1;
    // Set by RequestBatchDownload/RequestDirectoryDownload, consumed by the
    // session thread.
    struct FolderRequest {
        std::vector<DownloadRoot> roots;
        bool batch = false;
        bool show_hidden = false;
    };
    std::optional<FolderRequest> folder_request_;
    FolderDownload folder_;
    // Transfer id -> local folder for the walk's transfers, so an offer lands
    // in the mirrored tree instead of the receive root.
    std::map<uint32_t, std::string> folder_transfers_;
    // Transfers the walk turned away while cancelling. An offer that was
    // already in flight is refused too instead of landing in the receive root.
    std::set<uint32_t> ignored_transfers_;

    mutable std::mutex file_mutex_;
    std::condition_variable file_work_cv_;
    mutable std::mutex receive_directory_mutex_;
    std::string file_receive_directory_;
    std::deque<FileUpload> uploads_;
    std::deque<PendingUploadRoot> pending_upload_roots_;
    FileUpload last_upload_;
    FileDownload download_;
    // Same-name handling (protocol v69): the prompts waiting for the operator
    // and the answers already given, both owned by the session thread. An
    // upload and a download can be held at the same time, so the prompts form
    // a queue; ViewerStatus shows the front and AnswerFileConflict() answers
    // it.
    std::deque<PendingFileConflict> conflicts_;
    std::deque<ConflictAnswer> conflict_answers_;
    // Remembered choice for the rest of the queue: 0 ask, 1 overwrite,
    // 2 skip. Set by an answer with `remember` and cleared when the
    // queue empties.
    int conflict_policy_ = 0;
    std::thread file_worker_;
    bool file_worker_stop_ = false;
    // Bumped whenever the queue is purged; a worker that was walking a folder
    // or hashing a file then discards its result instead of re-adding it.
    uint64_t upload_epoch_ = 0;
    // Set by CancelUploads(); the session thread turns it into a purge.
    std::atomic<bool> upload_cancel_{false};
    // Set by CancelDownload(); the session thread cancels the active transfer.
    std::atomic<bool> download_cancel_{false};
    uint32_t next_file_id_ = 1;
    // Finished transfers wait here for the page's audit drain. The session
    // thread appends, the UI thread takes; a queue that is never drained keeps
    // only its newest entries.
    std::mutex completed_mutex_;
    std::deque<CompletedFile> completed_files_;

    // Pointer state crosses the same way, but only the newest update is kept:
    // a viewer that falls behind wants where the pointer is now, not a replay.
    mutable std::mutex cursor_mutex_;
    std::optional<chast::CursorUpdate> pending_cursor_;
    std::map<uint32_t, chast::CursorUpdate> pending_display_cursors_;
    uint64_t cursor_updates_ = 0;

    // A switch is a single newest target, for the same reason: the viewer
    // wants where the picker last pointed, not a tour of the list it passed
    // through.
    mutable std::mutex switch_mutex_;
    struct PendingSwitch {
        uint16_t display = chast::kDisplayAuto;
        uint64_t sequence = 0;
        uint64_t caller_id = 0;
        uint64_t topology_revision = 0;
    };
    uint64_t switch_sequence_ = 0;
    std::optional<PendingSwitch> pending_switch_;
    std::optional<PendingSwitch> latest_switch_;
    std::mutex displays_mutex_;
    std::deque<chast::CaptureDisplaysRequest> pending_displays_;
    std::map<uint32_t, std::shared_ptr<FrameSink>> pending_display_sinks_;

    // Mode requests use the same newest-wins slots: a list answer for a
    // display the picker left is useless, and an unsent mode change is
    // superseded by the one the operator clicked last.
    struct PendingMode {
        uint16_t display = 0;
        uint16_t width = 0;
        uint16_t height = 0;
        uint16_t refresh_hz = 0;
        uint64_t sequence = 0;
        uint64_t caller_id = 0;
        uint64_t topology_revision = 0;
    };
    mutable std::mutex mode_mutex_;
    std::optional<PendingMode> pending_mode_list_, latest_mode_list_;
    std::optional<PendingMode> pending_mode_set_;
    std::optional<PendingMode> latest_mode_set_;
    uint64_t mode_sequence_ = 0;

    // Follow toggles are a snapshot too: only the state the menu last showed
    // matters, so an unsent request is replaced rather than queued.
    mutable std::mutex follow_mutex_;
    struct PendingFollow { uint8_t flags; uint64_t sequence; uint64_t caller_id; };
    std::optional<PendingFollow> pending_follow_, latest_follow_;
    uint64_t follow_sequence_ = 0;

    // Cursor hints are a snapshot too: only the latest pointer position
    // matters to the host overlay.
    mutable std::mutex cursor_hint_mutex_;
    std::optional<chast::ShowCursorHint> pending_show_cursor_;

    // Annotation order is part of the drawing semantics, so this is a bounded
    // FIFO rather than the newest-value slots used for pointer hints.
    mutable std::mutex annotation_mutex_;
    std::deque<chast::AnnotationMessage> pending_annotations_;

    // Stream preferences are a snapshot, not a queue: the operator wants the
    // menu's last choice applied, not every intermediate one.
    mutable std::mutex stream_option_mutex_;
    std::optional<chast::StreamOptions> pending_stream_options_;

    // The host settings dialog edits a copy of the snapshot, so only its last
    // save matters; an unsent request is replaced by the next one.
    mutable std::mutex remote_config_mutex_;
    std::optional<std::pair<uint32_t, uint32_t>> pending_remote_config_;
};

}  // namespace chast_viewer
