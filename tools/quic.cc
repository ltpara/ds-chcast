// QUIC transport harness: capture -> encode -> MsQuic -> decode.
//
//   chast-quic serve   --port 4433 --codec h264 --seconds 10 [--display N] [--save sent.h264] [--input] [--clipboard] [--audio [--audio-silence-gate-ms N]] [--encoder auto|vpl|ffmpeg] [--audit-spool FILE] [--allow-port-forward] [--allow-terminal] [--allow-camera]
//   chast-quic connect --host 127.0.0.1 --port 4433 [--display N] [--save received.h264] [--record out.mp4] [--input] [--clipboard] [--audio [--audio-stream]] [--play [--audio-max-starved-ms N] [--audio-max-device-gap-ms N] [--audio-max-dropped-blocks N] [--audio-max-abs-av-skew-ms N] [--adaptive-jitter] [--audio-arrival-phase-correction] [--audio-render-buffer-ms N] [--audio-late-tolerance-ms N] [--audio-keep-late-blocks] [--audio-capture-anchor] [--audio-lead-ms N] [--audio-drift-correction] [--audio-drift-ppm N]] [--audit-ref HEX] [--access-ticket B64URL --access-ticket-seed B64URL [--access-ticket-renewal B64URL ...]]
//   chast-quic verify  --port 45433 --seconds 5 [--display N] [--merged] [--input-real] [--display-mode]
//                      [--file-upload] [--file-download] [--file-browse] [--port-forward] [--port-forward-denied] [--port-forward-local] [--microphone] [--privacy]
//                      [--terminal] [--terminal-denied] [--camera] [--camera-denied] [--sas] [--stream-options] [--idle-disconnect] [--annotation-overlay] [--encoder auto|vpl|ffmpeg]
//                      [--netem [--audio [--audio-stream] [--play [--audio-arrival-phase-correction] [--audio-render-buffer-ms N] [--audio-capture-anchor] [--audio-lead-ms N] [--audio-drift-correction] [--audio-drift-ppm N]]]]] [--record out.mp4]
//                      [--netem-delay-ms N] [--netem-jitter-ms N] [--netem-loss-percent X] [--netem-rate-kbps N] [--audio-reorder-wait-ms N] [--audio-late-tolerance-ms N] [--audio-keep-late-blocks] [--audio-preserve-reanchor-queue]
//                      [--audio-max-starved-ms N] [--audio-max-device-gap-ms N] [--audio-max-dropped-blocks N] [--audio-max-abs-av-skew-ms N]
//
// serve runs the sender: one client connects, the actual encoder codec and
// picture size are announced, and every access unit is written to a
// server-initiated unidirectional stream. connect runs the receiver: it
// reassembles the frames, checks the per-frame CRC32, decodes each access unit
// on the hardware VPL decoder, and reports counts plus a digest of the decoded
// picture content.
//
// verify runs both ends in one process and closes the loop: it replays the
// stream the server actually sent through chast-decode's access-unit splitter
// and a fresh decoder, and requires the receiver's frame count and content
// digest to match. That is the repeatable proof that the bytes crossing QUIC
// decoded into the same pictures the sender encoded. No display is involved.
//
// With --input the serve end accepts InputEvents and injects them, connect
// replays a scripted pointer/key sequence (for real: the pointer moves and a
// Shift+A is typed), and verify also closes that loop: the events the server
// received must equal the ones the client sent, in order, and every one must
// have been injected. verify injects in dry-run mode unless --input-real is
// given, so a normal test run never touches the real pointer; keys are left
// out of the script in that mode, because a test must not type into whatever
// window happens to be focused.
//
// Hello carries a display index: connect --display N asks serve to capture the
// Nth output of the announced list, and serve creates its capturer only after
// Hello arrives so the choice can be honoured. Without --display the client
// leaves the choice to the server, whose own --display is the fallback
// (primary when unset). verify always asks for display 0 and checks that the
// announced origin and picture size are that display's rect; verify --merged
// asks for the merged layout of every output instead.
//
// Access control: serve --token T requires Hello to carry T and spends it on
// the first accepted viewer unless --token-reuse is given; --token auto
// generates and prints one. --approve asks on stdin before letting a viewer
// in. serve --password P installs a permanent password and
// --auth-mode password|click|both picks the policy; --totp-secret B enables
// 2FA. connect --token/--password/--totp (or --totp-secret to compute the
// code) send those credentials, and a refusal prints the server's reason.
// verify exercises the refusal paths on throwaway servers.
//
// With --clipboard the serve end mirrors the clipboard and connect prints what
// the host sends. verify always covers this path with an in-memory clipboard
// shared by both ends: the viewer uploads one item carrying text, HTML, RTF
// and a DIB, the host writes all four, and only then does the emulated host
// clipboard change so the viewer must receive exactly one update. Exact counts
// prove neither side echoes the other's content back.
//
// verify also covers viewer file uploads when --file-upload is given: a fresh
// 300 KiB file, a deliberately truncated first attempt that leaves a resumable
// prefix, the same offer resumed from that prefix, one file placed below a
// relative directory, and a file whose advertised digest cannot match. The
// host must finalize the three complete files (the folder one in its nested
// directory), keep the prefix (its answer names the offset), and delete the
// refused upload's partial file.
//
// --file-download runs the same channel the other way: the host offers a
// deterministic file, the viewer accepts it, checks the bytes against the
// offered digest and reports the result back to the host.
//
// --port-forward makes verify start a loopback TCP echo endpoint, register it
// with the in-process host (serve --allow-port-forward enables the same path
// for real sessions), push a payload spanning several chunks through one
// forwarded connection and compare every echoed byte. The host dials the
// endpoint itself, so the check covers the real TCP relay, not a simulation.
// --port-forward-denied leaves the host gate closed: the viewer's request must
// be refused and the session must keep streaming video afterwards.
// --port-forward-local drives the viewer-side listener a GUI session uses
// (PortForwardClient): an ordinary local TCP client connects to 127.0.0.1 and
// gets the payload back through the host's relay.
//
// --terminal starts the in-process host with terminal access (serve
// --allow-terminal does the same for real sessions), asks for a 100x30 console,
// types `echo CHAST_TTY_OK` and exits the shell. The check requires the marker
// in the console output and a clean TerminalStop from the host, which proves
// the real ConPTY relay ran, not a simulation. --terminal-denied keeps the
// host gate closed: every TerminalRequest must be refused and the session must
// keep streaming video.
//
// --camera lists the in-process host's cameras (serve --allow-camera does the
// same for real sessions) and, when the host has one, opens it and requires a
// few CRC-correct access units on CCAM before stopping it and waiting for the
// host's FIN. A host without a camera still proves the list round-trip.
// --camera-denied keeps the host gate closed: the list request must be refused
// without disturbing the session.
//
// With --audio the serve end captures the system sound through WASAPI and
// connect decodes the second uni-stream, printing packet/sample/energy
// counters. With --play connect also renders the decoded blocks through WASAPI
// and reports the playout latency and the A/V skew against the last frame age.
// and prints the player's buffer depth and underrun count, which is the only
// way the tool exercises the viewer's real render path. verify substitutes a
// generated 440 Hz tone (encoded by the real AAC codec) so it can assert packet
// counts, CRCs, decoded duration and energy without a sound card, and probes a
// server whose audio gate is closed. --audio-silence-gate-ms N changes how long
// digital silence must last before the loopback encoder stops (default 2000,
// 0 disables), so a soak can tell player starvation from host-side silence.
//
// With --microphone verify also covers the viewer uplink: a synthetic 440 Hz
// mono Opus source opens a CMIC stream on a host that granted the microphone,
// and an injected in-memory player on the host records the decoded PCM so the
// check can assert packet/frame counts, the tone's frequency and its RMS. The
// viewer then closes the stream, and a second probe connects to a host whose
// microphone gate is closed to prove CMIC is refused without disturbing video.
//
// With --stream-options verify walks the viewer's picture preferences on the
// running loopback stream: an explicit request for the encoder already in use,
// then Balanced at a 15 fps ceiling, the restore to High at the configured
// rate, a quality-only Balancing at that same rate (which must not add an IDR
// on H.264), and finally the other encoder family. The host must answer each
// one with the effective values, send a StreamInfo after every change, and
// report the other family either as produced (then restored) or as
// Unsupported. The flag is named after the channel because --quality already
// sets the VPL encoder quality for serve/connect/verify.

// Winsock 2 must precede windows.h, which the chast headers below pull in.
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <future>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "annexb.h"
#include "chast/access_ticket.h"
#include "chast/audio.h"
#include "chast/audio_continuity.h"
#include "chast/audio_reorder.h"
#include "chast/capture.h"
#include "chast/carrier.h"
#include "chast/decoder.h"
#include "chast/desktop.h"
#include "chast/display_mode.h"
#include "chast/encoder.h"
#include "chast/host_server.h"
#include "chast/host_settings.h"
#include "chast/identity.h"
#include "chast/png.h"
#include "chast/port_forward_client.h"
#include "chast/protocol.h"
#include "chast/quic.h"
#include "chast/security.h"
#include "crash_handler.h"
#include "mp4_recorder.h"
#include "netem_relay.h"

namespace {

// A five-format clipboard item for verify: text, HTML, RTF, a 2x2 32bpp DIB
// and the same pixels as PNG. Every format survives both the CCLB stream and
// the host's write-back.
chast::ClipboardContent rich_clipboard_probe(const std::string& text) {
    chast::ClipboardContent content;
    chast::ClipboardFormatData plain;
    plain.format = chast::ClipboardFormat::Text;
    plain.data.assign(text.begin(), text.end());
    content.formats.push_back(std::move(plain));
    chast::ClipboardFormatData html;
    html.format = chast::ClipboardFormat::Html;
    const std::string html_text = "<p>" + text + "</p>";
    html.data.assign(html_text.begin(), html_text.end());
    content.formats.push_back(std::move(html));
    chast::ClipboardFormatData rtf;
    rtf.format = chast::ClipboardFormat::Rtf;
    const std::string rtf_text = "{\\rtf1\\ansi " + text + "}";
    rtf.data.assign(rtf_text.begin(), rtf_text.end());
    content.formats.push_back(std::move(rtf));
    chast::ClipboardFormatData dib;
    dib.format = chast::ClipboardFormat::Dib;
    // BITMAPINFOHEADER (40 bytes) + two rows of two 32bpp pixels.
    dib.data.assign(40 + 16, 0);
    auto put32 = [&](size_t offset, uint32_t value) {
        dib.data[offset] = static_cast<uint8_t>(value);
        dib.data[offset + 1] = static_cast<uint8_t>(value >> 8);
        dib.data[offset + 2] = static_cast<uint8_t>(value >> 16);
        dib.data[offset + 3] = static_cast<uint8_t>(value >> 24);
    };
    put32(0, 40);
    put32(4, 2);
    put32(8, 2);
    dib.data[12] = 1;
    dib.data[14] = 32;
    put32(20, 16);
    for (size_t i = 40; i < dib.data.size(); ++i) {
        dib.data[i] = static_cast<uint8_t>(0x10 + i);
    }
    content.formats.push_back(std::move(dib));
    chast::ClipboardFormatData png;
    png.format = chast::ClipboardFormat::Png;
    const uint8_t png_pixels[16] = {
        0x20, 0x30, 0x40, 0xFF, 0x21, 0x31, 0x41, 0xFF,
        0x28, 0x38, 0x48, 0xFF, 0x29, 0x39, 0x49, 0xFF};
    std::string png_error;
    if (chast::encode_png_bgra(png_pixels, 2, 2, 8, png.data, &png_error)) {
        content.formats.push_back(std::move(png));
    }
    return content;
}

inline constexpr char kClipboardAfterOverflow[] =
    "chast clipboard: after over-limit \xE2\x9C\x93";

// In-memory clipboard shared by verify's server and its test driver. The
// baseline is only there to be primed; the changed item is released after the
// viewer's upload was written, so both directions have a deterministic order.
struct FakeClipboard {
    bool read(chast::ClipboardContent& content) {
        std::lock_guard<std::mutex> lock(mutex);
        ++reads;
        if (update_enabled && !update_sent) {
            update_sent = true;
            current = updated;
        }
        content = current;
        return true;
    }

    bool write(const chast::ClipboardContent& content) {
        std::lock_guard<std::mutex> lock(mutex);
        ++writes;
        written.push_back(content);
        last_write = content;
        current = content;
        cv.notify_all();
        return true;
    }

    bool wait_for_write(std::chrono::seconds timeout) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, timeout, [this] { return writes > 0; });
    }

    void enable_update() {
        std::lock_guard<std::mutex> lock(mutex);
        update_enabled = true;
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::string baseline_text = "chast clipboard: host baseline";
    // Past the legacy 256 KiB ClipboardUpdate limit on purpose: the rich item
    // must prove the CCLB stream carries larger text than the control message.
    std::string updated_text = std::string(300u * 1024u, 'u') +
                               "chast clipboard: host update \xE2\x9C\x93";
    chast::ClipboardContent baseline = rich_clipboard_probe(baseline_text);
    chast::ClipboardContent updated = rich_clipboard_probe(updated_text);
    chast::ClipboardContent current = baseline;
    chast::ClipboardContent last_write;
    std::vector<chast::ClipboardContent> written;
    uint64_t reads = 0;
    uint64_t writes = 0;
    bool update_enabled = false;
    bool update_sent = false;
};

// In-memory chat transcript shared by verify's host and its test driver. Each
// side records exactly what the other sent, so a missing, duplicated or
// reordered line fails the loopback's exact-match checks. The same probe also
// carries the composed text block the viewer injects on the host (v36).
struct ChatProbe {
    std::mutex mutex;
    std::vector<std::string> host_received;
    std::vector<std::string> host_texts;
};

inline constexpr char kHostChatLine[] = "chast chat: host to viewer";
inline constexpr char kViewerChatLine[] = "chast chat: viewer to host";
// UTF-8 "第一行" so the probe exercises multi-byte text, plus a newline that
// the host injector turns into a Return tap.
inline constexpr char kViewerTextLine[] =
    "chast text: \xE7\xAC\xAC\xE4\xB8\x80\xE8\xA1\x8C\nsecond line";

// apply_text counts one injection per Unicode code point, so the dry-run
// injector's applied counter grows by this much for kViewerTextLine.
size_t utf8_code_point_count(const char* text) {
    size_t count = 0;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p;
         ++p) {
        if ((*p & 0xC0) != 0x80) {
            ++count;
        }
    }
    return count;
}

// Deterministic payload for verify --file-upload. Several 64 KiB CFIL chunks
// of pseudo-random bytes, so a truncated or reordered transfer cannot match.
std::vector<uint8_t> file_probe_content(size_t size) {
    std::vector<uint8_t> bytes(size);
    uint32_t state = 0x9E3779B9u;
    for (size_t i = 0; i < size; ++i) {
        state = state * 1664525u + 1013904223u;
        bytes[i] = static_cast<uint8_t>(state >> 24);
    }
    return bytes;
}

// Deterministic, highly compressible text for verify --file-compression. The
// repeated line lets zstd shrink a 1 MiB file far below its size, so the probe
// can tell a v2 block stream from a raw v1 body by wire bytes alone.
inline constexpr size_t kFileCompressionProbeBytes = 1024u * 1024u;
std::vector<uint8_t> compression_probe_content(size_t size) {
    static constexpr char kLine[] =
        "chast file compression probe: the quick brown fox jumps over the lazy dog "
        "0123456789\n";
    std::vector<uint8_t> bytes;
    bytes.reserve(size);
    while (bytes.size() < size) {
        const size_t take = (std::min)(sizeof(kLine) - 1, size - bytes.size());
        bytes.insert(bytes.end(), kLine, kLine + take);
    }
    return bytes;
}

// The upload probe keeps its original file cases and adds metadata-only folder
// offers. The folder cases cover empty roots, nested empty trees, idempotent
// repeats, a mixed tree and a path that collides with a regular file.
inline constexpr size_t kFileProbeBytes = 300u * 1024u;
inline constexpr size_t kFileResumePrefix = 100u * 1024u;
inline constexpr size_t kFileDigestBytes = 64u * 1024u;
inline constexpr size_t kFileProbeOffers = 12;
inline constexpr size_t kFileProbeResults = 11;
inline constexpr size_t kFileProbeStoredFiles = 4;
// The browse probe seeds this text in a subfolder of the host's shared
// directory; its size and name let the listing check tell folder and file
// entries apart.
inline constexpr char kBrowseNestedText[] = "chast browse nested file\n";
// The browse probe uploads this text into the subfolder it just listed, the
// way the file browser's "upload here" button does.
inline constexpr char kBrowseUploadName[] = "chast-verify-browse-upload.txt";
inline constexpr char kBrowseUploadText[] = "uploaded into the browsed folder\n";
// The browse probe also seeds a hidden file at the root. The default listing
// must omit it and the show-hidden view must carry it, like RustDesk.
inline constexpr char kBrowseHiddenName[] = "chast-verify-hidden.bin";
inline constexpr char kBrowseHiddenText[] = "hidden\n";

// The port-forward probe's payload crosses several CPFW chunks in each
// direction, and its last chunk is short.
inline constexpr size_t kPortForwardProbeBytes =
    5u * chast::kMaxPortForwardChunkBytes + 123u;
inline constexpr uint32_t kPortForwardProbeId = 0x0F11E002u;
inline constexpr uint32_t kPortForwardProbeConnection = 1;

// The terminal probe's console and command. The marker is typed into a real
// shell; it has to show up twice (the console echoes the typed line, then the
// shell prints it), which fails if the command was never executed.
inline constexpr uint32_t kTerminalProbeId = 0x0F11E003u;
inline constexpr uint16_t kTerminalProbeColumns = 100;
inline constexpr uint16_t kTerminalProbeRows = 30;
inline constexpr char kTerminalProbeMarker[] = "CHAST_TTY_OK";

// The camera probe stops after this many encoded access units: enough to show
// the stream runs, few enough to keep the test short on any camera.
inline constexpr uint64_t kCameraProbeFrames = 3;

bool same_clipboard_content(const chast::ClipboardContent& left,
                            const chast::ClipboardContent& right) {
    if (left.formats.size() != right.formats.size()) {
        return false;
    }
    for (size_t i = 0; i < left.formats.size(); ++i) {
        if (left.formats[i].format != right.formats[i].format ||
            left.formats[i].data != right.formats[i].data) {
            return false;
        }
    }
    return true;
}

const char* audio_codec_name(chast::AudioCodec codec) {
    switch (codec) {
        case chast::AudioCodec::AAC:
            return "AAC-LC";
        case chast::AudioCodec::Opus:
            return "Opus";
    }
    return "unknown";
}

// verify's stand-in for a real capture endpoint: a 440 Hz tone at the
// encoder's rate, paced against the steady clock and encoded with the real
// codec. It makes the loopback check cover encode -> wire -> decode without
// depending on a sound card. The system-sound probe uses the loopback interface
// with an AAC stereo encoder; the microphone probe uses the capture interface
// with a mono Opus encoder.
template <typename Base>
class SyntheticToneCapture final : public Base {
public:
    SyntheticToneCapture(std::unique_ptr<chast::IAudioEncoder> encoder,
                         chast::AudioCodec codec)
        : encoder_(std::move(encoder)) {
        info_.enabled = true;
        info_.codec = codec;
        info_.sample_rate = encoder_->sample_rate();
        info_.channels = encoder_->channels();
        info_.bitrate = encoder_->bitrate();
        info_.frame_samples = encoder_->frame_samples();
        info_.extradata = encoder_->extradata();
    }

    ~SyntheticToneCapture() override { stop(); }

    void start() override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (thread_.joinable() || stopping_.load()) {
            return;
        }
        thread_ = std::thread(&SyntheticToneCapture::run, this);
    }

    void stop() override {
        stopping_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    bool take_packet(chast::EncodedAudio& packet) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty()) {
            return false;
        }
        packet = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

    bool failed() const override { return failed_.load(); }

    std::string error() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return error_;
    }

    chast::AudioInfo info() const override { return info_; }

    chast::AudioCaptureStats stats() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return stats_;
    }

private:
    static constexpr size_t kQueuePackets = 32;
    static constexpr double kToneHz = 440.0;
    static constexpr double kAmplitude = 0.30;
    static constexpr double kTwoPi = 6.28318530717958647692;

    void run() {
        using Clock = std::chrono::steady_clock;
        const uint32_t rate = encoder_->sample_rate();
        const uint16_t channels = encoder_->channels();
        const size_t frame_samples = encoder_->frame_samples();
        if (rate == 0 || channels == 0 || frame_samples == 0) {
            fail("the encoder reported an empty format");
            return;
        }
        auto steady_ms = [](Clock::time_point time) {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch())
                    .count());
        };
        const auto start = Clock::now();
        const uint64_t start_ms = steady_ms(start);
        const double step = kTwoPi * kToneHz / static_cast<double>(rate);
        std::vector<int16_t> samples(frame_samples * channels);
        double phase = 0.0;
        uint64_t produced = 0;
        // The frame count follows the wall clock, not the sleep cadence: a
        // late wake-up emits the frames it missed so the tone's duration
        // always matches the session instead of drifting slow on coarse
        // Windows timers.
        while (!stopping_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (stopping_.load()) {
                break;
            }
            const uint64_t due = (steady_ms(Clock::now()) - start_ms) * rate / 1000;
            while (!stopping_.load() && produced + frame_samples <= due) {
                for (size_t i = 0; i < frame_samples; ++i) {
                    const int16_t value = static_cast<int16_t>(
                        std::lround(std::sin(phase) * kAmplitude * 32767.0));
                    for (uint16_t ch = 0; ch < channels; ++ch) {
                        samples[i * channels + ch] = value;
                    }
                    phase += step;
                }
                phase = std::fmod(phase, kTwoPi);
                const uint64_t capture_ms = start_ms + produced * 1000 / rate;
                std::vector<chast::EncodedAudio> encoded;
                const chast::Error result =
                    encoder_->encode(samples.data(), frame_samples, capture_ms, encoded);
                if (!result.ok()) {
                    fail(result.to_string());
                    return;
                }
                produced += frame_samples;
                for (chast::EncodedAudio& packet : encoded) {
                    enqueue(std::move(packet));
                }
            }
        }
    }

    void enqueue(chast::EncodedAudio packet) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (failed_.load()) {
            return;
        }
        while (queue_.size() >= kQueuePackets) {
            queue_.pop_front();
            ++stats_.dropped;
        }
        queue_.push_back(std::move(packet));
        ++stats_.packets;
    }

    void fail(std::string message) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!failed_.exchange(true)) {
                error_ = std::move(message);
            }
        }
        stopping_.store(true);
    }

    std::unique_ptr<chast::IAudioEncoder> encoder_;
    chast::AudioInfo info_;
    std::thread thread_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> failed_{false};
    mutable std::mutex mutex_;
    std::deque<chast::EncodedAudio> queue_;
    chast::AudioCaptureStats stats_;
    std::string error_;
};

using SyntheticCapture = SyntheticToneCapture<chast::ILoopbackCapture>;
using SyntheticMicrophoneCapture = SyntheticToneCapture<chast::IMicrophoneCapture>;

std::unique_ptr<chast::ILoopbackCapture> make_synthetic_capture(std::string* error) {
    // Mirrors WasapiLoopbackCapture: 48 kHz stereo Opus at the loopback path's
    // default bitrate. AAC is still supported by the library, but the tool and
    // the host's real capture must exercise the same codec.
    chast::AudioEncoderConfig config;
    config.codec = chast::AudioCodec::Opus;
    config.sample_rate = 48000;
    config.channels = 2;
    config.bitrate = 128000;
    std::unique_ptr<chast::IAudioEncoder> encoder = chast::create_opus_encoder(config, error);
    if (!encoder) {
        return nullptr;
    }
    return std::make_unique<SyntheticCapture>(std::move(encoder), chast::AudioCodec::Opus);
}

std::unique_ptr<chast::IMicrophoneCapture> make_synthetic_microphone_capture(
    std::string* error) {
    chast::AudioEncoderConfig config;
    config.codec = chast::AudioCodec::Opus;
    config.sample_rate = 48000;
    config.channels = 1;
    config.bitrate = 32000;
    std::unique_ptr<chast::IAudioEncoder> encoder =
        chast::create_opus_encoder(config, error);
    if (!encoder) {
        return nullptr;
    }
    return std::make_unique<SyntheticMicrophoneCapture>(std::move(encoder),
                                                       chast::AudioCodec::Opus);
}

// Host-side stand-in for the speaker renderer, injected through
// HostServerConfig::microphone_player. It keeps the decoded PCM so verify can
// assert the microphone stream carried the expected tone instead of trusting
// counters alone.
class MicrophoneRecorder {
public:
    void record(const chast::DecodedAudio& block) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++packets_;
        const size_t channels = block.channels == 0 ? 1 : block.channels;
        sample_rate_ = block.sample_rate;
        channels_ = block.channels;
        sample_count_ += block.samples.size() / channels;
        if (samples_.size() < kMaxSamples) {
            const size_t room = kMaxSamples - samples_.size();
            const size_t take = (std::min)(room, block.samples.size());
            samples_.insert(samples_.end(), block.samples.begin(),
                            block.samples.begin() + static_cast<std::ptrdiff_t>(take));
        }
    }

    uint64_t packets() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return packets_;
    }

    struct Result {
        uint64_t packets = 0;
        uint64_t samples = 0;
        uint32_t sample_rate = 0;
        uint16_t channels = 0;
        double rms = 0.0;
        double frequency_hz = 0.0;
    };

    Result result() const {
        std::lock_guard<std::mutex> lock(mutex_);
        Result out;
        out.packets = packets_;
        out.samples = sample_count_;
        out.sample_rate = sample_rate_;
        out.channels = channels_;
        if (channels_ != 1 || samples_.size() < 2 || sample_rate_ == 0) {
            return out;
        }
        // Ignore the first and last 50 ms so the codec's priming and the
        // truncation at stop cannot bias the estimate.
        const size_t margin = (std::min)(samples_.size() / 4,
                                         static_cast<size_t>(sample_rate_ / 20));
        double energy = 0.0;
        size_t counted = 0;
        uint64_t positive_crossings = 0;
        for (size_t i = 0; i < samples_.size(); ++i) {
            const double value = static_cast<double>(samples_[i]);
            if (i < margin || i + margin >= samples_.size()) {
                continue;
            }
            energy += value * value;
            ++counted;
            if (i > 0 && samples_[i - 1] <= 0 && samples_[i] > 0) {
                ++positive_crossings;
            }
        }
        if (counted == 0) {
            return out;
        }
        out.rms = std::sqrt(energy / static_cast<double>(counted));
        out.frequency_hz = static_cast<double>(positive_crossings) *
                           static_cast<double>(sample_rate_) / static_cast<double>(counted);
        return out;
    }

private:
    static constexpr size_t kMaxSamples = 48000 * 20;
    mutable std::mutex mutex_;
    uint64_t packets_ = 0;
    uint64_t sample_count_ = 0;
    uint32_t sample_rate_ = 0;
    uint16_t channels_ = 0;
    std::vector<int16_t> samples_;
};

class RecordingMicrophonePlayer final : public chast::IAudioPlayer {
public:
    using RenderSink = std::function<void(const int16_t*, size_t, uint16_t, int64_t)>;
    RecordingMicrophonePlayer(std::shared_ptr<MicrophoneRecorder> recorder, RenderSink sink)
        : recorder_(std::move(recorder)), render_sink_(std::move(sink)) {}

    chast::Error start() override { return chast::Error::success(); }
    void stop() override {}
    chast::Error push(const chast::DecodedAudio& audio) override {
        recorder_->record(audio);
        // The host trains its echo canceller on PCM the endpoint accepted, so
        // the loopback substitute reports the same accepted playback.
        if (render_sink_ && !muted_ && !audio.samples.empty() &&
            audio.sample_rate == 48000 && audio.channels >= 1 && audio.channels <= 2 &&
            audio.samples.size() % audio.channels == 0) {
            const auto audible_start_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            render_sink_(audio.samples.data(), audio.samples.size() / audio.channels,
                         audio.channels, audible_start_ms);
        }
        return chast::Error::success();
    }
    void set_clock_offset(int64_t) override {}
    void set_lead_ms(uint32_t) override {}
    void set_mute(bool mute) override { muted_ = mute; }
    bool muted() const override { return muted_; }

    chast::AudioPlayerStats stats() const override {
        chast::AudioPlayerStats stats;
        stats.packets = recorder_->packets();
        return stats;
    }
    std::string error() const override { return {}; }

private:
    std::shared_ptr<MicrophoneRecorder> recorder_;
    RenderSink render_sink_;
    bool muted_ = false;
};

// A zero rate disables shaping. Keep that branch finite so diagnostics and
// custom weak-link runs cannot turn their acceptance budget into infinity.
double weak_link_frame_age_budget_ms(uint64_t keyframe_bytes, uint32_t rate_kbps,
                                     double delay_ms, double queue_ms) {
    const double transit_ms =
        rate_kbps == 0 ? 0.0
                       : static_cast<double>(keyframe_bytes) * 8.0 /
                             static_cast<double>(rate_kbps);
    return (std::min)(3000.0, transit_ms + delay_ms * 2.0 + queue_ms);
}

int test_weak_link_frame_age_budget() {
    bool passed = true;
    auto expect = [&](double actual, double low, double high, const char* what) {
        const bool ok = actual > low && actual <= high;
        passed = passed && ok;
        std::printf("%s %s (%.0f ms)\n", ok ? "ok  " : "FAIL", what, actual);
    };
    expect(weak_link_frame_age_budget_ms(262144, 1000, 80.0, 500.0), 2750.0, 3000.0,
           "a large key frame stays inside the fixed three-second ceiling");
    expect(weak_link_frame_age_budget_ms(120000, 1000, 80.0, 500.0), 1600.0, 1650.0,
           "a smaller key frame tightens the diagnostic budget");
    const double fast = weak_link_frame_age_budget_ms(262144, 2000, 80.0, 500.0);
    const double slow = weak_link_frame_age_budget_ms(262144, 1000, 80.0, 500.0);
    expect(slow - fast, 1000.0, 1100.0, "the diagnostic budget tracks the link rate");
    const double unlimited = weak_link_frame_age_budget_ms(262144, 0, 80.0, 500.0);
    expect(unlimited, 650.0, 670.0, "zero rate has a finite unlimited-bandwidth budget");
    std::printf("%s weak-link frame-age budget\n", passed ? "ok  " : "FAIL");
    return passed ? 0 : 1;
}
int test_microphone_render_reference() {
    bool passed = true;
    for (const uint16_t channels : {uint16_t{1}, uint16_t{2}}) {
        chast::AudioReference reference;
        reference.acquire();
        auto recorder = std::make_shared<MicrophoneRecorder>();
        chast::DecodedAudio block;
        block.sample_rate = 48000;
        block.channels = channels;
        block.samples.assign(4800 * channels, 1200); // 100 ms of audible PCM.
        if (channels == 2)
            for (size_t i = 1; i < block.samples.size(); i += 2) block.samples[i] = -600;
        const auto started = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        unsigned callbacks = 0;
        RecordingMicrophonePlayer player(recorder,
            [&](const int16_t* pcm, size_t frames, uint16_t rendered_channels, int64_t audible_ms) {
                ++callbacks;
                const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                const bool valid = pcm == block.samples.data() && frames == 4800 &&
                    rendered_channels == channels && audible_ms >= started && audible_ms <= now;
                passed = passed && valid;
                if (valid) reference.push_rendered(pcm, frames, rendered_channels, audible_ms);
            });
        passed = player.push(block).ok() && passed;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        int16_t rendered[2]{};
        passed = reference.read_delayed(1, 0, rendered) && passed;
        passed = passed && rendered[0] == 1200 && rendered[1] == (channels == 1 ? 1200 : -600);
        player.set_mute(true);
        player.push(block);
        player.set_mute(false);
        block.sample_rate = 44100;
        player.push(block);
        block.sample_rate = 48000;
        block.channels = 0;
        player.push(block);
        block.channels = 3;
        player.push(block);
        block.channels = 2;
        block.samples.resize(3);
        player.push(block);
        block.samples.clear();
        player.push(block);
        passed = passed && callbacks == 1;
        reference.release();
    }
    std::printf("%s microphone render reference: mono/stereo PCM, timestamps, mute and format guards\n",
                passed ? "ok  " : "FAIL");
    return passed ? 0 : 1;
}

// True when the last socket call failed only because a non-blocking socket
// would have waited; every other error is a real failure.
bool socket_would_block() {
    const int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS || error == WSAEALREADY;
}

// A loopback TCP echo endpoint for verify --port-forward. It listens on an
// ephemeral port for the whole run, echoes every byte of each accepted
// connection until the peer half-closes, and then shuts its own write side
// down. The host's relay is the only client, so the bytes that come back are
// the ones the viewer pushed through QUIC.
class PortForwardEcho {
public:
    ~PortForwardEcho() { stop(); }

    bool start(std::string* error) {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            *error = "WSAStartup failed";
            return false;
        }
        wsa_started_ = true;
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == INVALID_SOCKET) {
            *error = "echo socket: " + last_error();
            stop();
            return false;
        }
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) ==
            SOCKET_ERROR) {
            *error = "echo bind: " + last_error();
            stop();
            return false;
        }
        if (listen(listener_, 4) == SOCKET_ERROR) {
            *error = "echo listen: " + last_error();
            stop();
            return false;
        }
        sockaddr_in bound{};
        int bound_length = sizeof(bound);
        if (getsockname(listener_, reinterpret_cast<sockaddr*>(&bound), &bound_length) ==
            SOCKET_ERROR) {
            *error = "echo getsockname: " + last_error();
            stop();
            return false;
        }
        port_ = ntohs(bound.sin_port);
        thread_ = std::thread([this] { serve(); });
        return true;
    }

    void stop() {
        stop_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
        if (listener_ != INVALID_SOCKET) {
            closesocket(listener_);
            listener_ = INVALID_SOCKET;
        }
        if (wsa_started_) {
            WSACleanup();
            wsa_started_ = false;
        }
    }

    uint16_t port() const { return port_; }

private:
    static std::string last_error() {
        return std::to_string(WSAGetLastError());
    }

    void serve() {
        while (!stop_.load()) {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(listener_, &readable);
            timeval wait{0, 100 * 1000};
            if (select(0, &readable, nullptr, nullptr, &wait) <= 0) {
                continue;
            }
            SOCKET client = accept(listener_, nullptr, nullptr);
            if (client == INVALID_SOCKET) {
                continue;
            }
            // The timeouts keep stop() from waiting on a connection whose peer
            // stopped reading or never closes.
            DWORD timeout = 200;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                       reinterpret_cast<const char*>(&timeout), sizeof(timeout));
            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                       reinterpret_cast<const char*>(&timeout), sizeof(timeout));
            std::array<char, 64 * 1024> buffer{};
            while (!stop_.load()) {
                const int got = recv(client, buffer.data(),
                                     static_cast<int>(buffer.size()), 0);
                if (got == 0) {
                    break;
                }
                if (got == SOCKET_ERROR) {
                    if (WSAGetLastError() == WSAETIMEDOUT) {
                        continue;
                    }
                    break;
                }
                size_t sent = 0;
                while (sent < static_cast<size_t>(got) && !stop_.load()) {
                    const int written =
                        send(client, buffer.data() + sent, got - static_cast<int>(sent), 0);
                    if (written == SOCKET_ERROR) {
                        if (WSAGetLastError() == WSAETIMEDOUT) {
                            continue;
                        }
                        break;
                    }
                    sent += static_cast<size_t>(written);
                }
                if (sent < static_cast<size_t>(got)) {
                    break;
                }
            }
            shutdown(client, SD_SEND);
            closesocket(client);
        }
    }

    SOCKET listener_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    bool wsa_started_ = false;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

struct Options {
    std::string mode;
    std::string bind = "127.0.0.1";
    std::string host = "127.0.0.1";
    uint16_t port = 4433;
    // connect/verify: how the QUIC datagrams reach the peer. "udp" dials the
    // host directly; "tcp"/"ws" tunnel them through the host's carrier, which
    // still runs the same QUIC handshake on both ends. serve always listens on
    // both UDP and the carrier.
    std::string transport = "udp";
    // connect/verify: carrier endpoint override for a relay or a manually
    // forwarded port. Empty means the host's QUIC port + 1.
    std::string carrier;
    // connect/verify: select this host on a shared multiplexing carrier.
    // Empty host id means the carrier endpoint serves one host on its own
    // port, which is what a relay port does.
    std::string carrier_host_id;
    std::string carrier_token;
    // serve: fallback output when the client does not ask for one.
    // connect: the output to ask the server for.
    size_t display = 0;
    bool display_set = false;
    chast::VideoCodec codec = chast::VideoCodec::H264;
    // connect/verify: the chroma to vote for in Hello. The tool's decoders can
    // always decode 4:4:4 VP9, so the capability is advertised separately and
    // only the preference follows this option.
    chast::VideoChroma chroma = chast::VideoChroma::Yuv420;
    bool chroma_set = false;
    // serve/verify: pin the hardware encoder family instead of Auto's
    // oneVPL-then-FFmpeg order.
    chast::EncoderBackend encoder = chast::EncoderBackend::Auto;
    bool encoder_set = false;
    UINT bitrate_kbps = 0;
    UINT framerate = 30;
    float quality = 0.67f;
    UINT keyframe_ms = 0;
    // Receiver-side: ask for an IDR this often, exercising the control stream
    // and the sender's key-frame-on-request path.
    UINT keyframe_request_ms = 0;
    // serve: accept and inject InputEvents. connect: send the scripted input
    // sequence once the handshake reports input enabled. verify: the same,
    // and check that the server observed exactly the events the client sent.
    bool input = false;
    // serve: mirror clipboard text through the real clipboard. connect: print
    // the texts the host sends. verify: the same as serve with a fake backend
    // and checks in both directions.
    bool clipboard = false;
    // serve: capture the system sound through WASAPI. connect: require and
    // decode the audio stream, printing its counters. verify always turns
    // this on with a synthetic source.
    bool audio = false;
    // connect only: render the decoded audio through WASAPI as well, so the
    // real playback path reports its buffer and underruns. Implies --audio.
    bool play = false;
    // connect/verify: keep system audio on the reliable stream instead of the
    // v35 QUIC DATAGRAM transport, for A/B measurements on the same build.
    bool audio_stream = false;
    chast::AudioContinuityBudget audio_continuity_budget;
    // Only with --play: grow the playout lead when arrivals miss their slots,
    // mirroring a jitter buffer that adapts to the observed link.
    bool adaptive_jitter = false;
    // Keep the WASAPI path active in loopback playback probes without emitting
    // their synthetic tone to the local speakers.
    bool mute_playback = false;
    int64_t audio_jitter_max_ms = 120;
    int64_t audio_jitter_step_ms = 40;
    int64_t audio_jitter_window_ms = 500;
    uint32_t audio_late_tolerance_ms = 20;
    // Probe-only control for isolating deadline drops from overflow and
    // stall re-anchoring. It does not turn the player into a raw PCM FIFO.
    bool audio_keep_late_blocks = false;
    // Probe-only comparison for PCM already queued when a burst arrives.
    bool audio_preserve_reanchor_queue = false;
    uint32_t audio_reorder_wait_ms = 20;
    bool audio_playout_trace = false;
    // Only with --play: schedule on the host capture timeline with a fixed
    // lead instead of anchoring on arrival, so the same build can A/B the
    // sender-time playout the status doc recommends against the adaptive one.
    bool audio_capture_anchor = false;
    uint32_t audio_lead_ms = 40;
    // Only with --play: correct the slow drift between the host capture clock
    // and the local timeline by moving the clock offset instead of the lead.
    // Implies capture anchoring; experimental and off by default.
    bool audio_drift_correction = false;
    uint32_t audio_render_buffer_ms = 120;
    bool audio_arrival_phase_correction = false;
    // Only with --play: skew the receiver's capture stamps by this many parts
    // per million to simulate a drifting host clock on a single machine. The
    // sign follows the timestamp: negative schedules blocks earlier over time,
    // which drains the lead. 0 disables the injection.
    int audio_drift_ppm = 0;
    // serve: stop encoding after this much digital silence (0 disables the
    // gate). The soak harness turns the gate off so host silence is not
    // counted as player starvation.
    uint32_t audio_silence_gate_ms = 2000;
    // verify only: the host encodes a generated 440 Hz tone instead of opening
    // the real loopback endpoint, so the check needs no sound card.
    bool synthetic_audio = false;
    // verify only: cover the viewer microphone uplink. The host grants the
    // microphone and gets an in-memory player; the viewer sends a synthetic
    // mono Opus tone through CMIC. A second probe checks the closed gate.
    bool microphone = false;
    // verify only: cover privacy mode on a host that allows it. The viewer
    // turns the overlay on, checks the stream still carries desktop content,
    // then turns it off; a second probe checks the closed gate.
    bool privacy = false;
    // verify only: cover Ctrl+Alt+Del. The host gets an in-memory send callback
    // that reports success, so the request/answer channel runs without touching
    // the real secure desktop; a second probe checks a host with no callback
    // answers Unsupported instead.
    bool sas = false;
    // verify only: cover the idle auto-disconnect. Viewer input must keep the
    // session alive across the timeout; a quiet session must be closed by the
    // host itself, and a host with the timeout off must leave it open.
    bool idle_disconnect = false;
    // verify only: draw through the real HostServer so its per-monitor layered
    // annotation windows are created, then inspect visibility, styles, pixels
    // and teardown. This needs an interactive Default desktop.
    bool annotation_overlay = false;
    // verify only: walk the viewer's picture preferences. A quality/frame-rate
    // change and its restore must be answered with the effective values and
    // followed by a StreamInfo; the other encoder family is requested to prove
    // that Ok and Unsupported both describe what the host can really produce.
    bool stream_options = false;
    // The in-memory host player the microphone probe injects, shared with
    // run_verify so it can inspect the decoded PCM after the session.
    std::shared_ptr<MicrophoneRecorder> microphone_recorder;
    // connect only: upload this text once after the handshake, for checking a
    // host's real clipboard write path. Implies --clipboard.
    std::string send_clipboard;
    // verify only: the server's clipboard backend and the test driver's view.
    // When set, the real clipboard is never touched.
    std::shared_ptr<FakeClipboard> fake_clipboard;
    // verify only: the shared chat transcript. The host greets the viewer when
    // the stream is announced and records the viewer's reply; the viewer sends
    // its line once the stream is live.
    std::shared_ptr<ChatProbe> chat_probe;
    // serve only: accept input but stop at the OS boundary. Lets the Flutter
    // viewer exercise its full send path against a server on the same machine
    // without the injected events looping back into the viewer's own window.
    bool input_dry_run = false;
    // serve: print every InputEvent the server observes, for diagnosing
    // the viewer's mapping.
    bool dump_input = false;
    // serve/verify: scale the published NV12 picture to this percent once,
    // 2.5 s into the session, to exercise the live resize path without a lossy
    // link. 0 leaves the host's own ladder alone; verify defaults to 75.
    uint32_t resolution = 0;
    // serve and verify: send a StreamInfo with the current description once,
    // two seconds in. serve uses it to exercise a viewer's update path without
    // changing the host's display mode; verify turns it on to cover the wire
    // and session layers.
    bool reannounce = false;
    // verify only: really call SendInput instead of stopping at the OS
    // boundary. Keys are left out of the script in that mode, because a test
    // run must not type into whatever window happens to be focused; the key
    // path is covered by the dry run and the injector's own checks.
    bool input_real = false;
    // verify only: also exercise the display-mode channel end to end. The
    // probe lists the streamed output's modes, sends a no-op request, changes
    // to another mode, restores the original and finally asks for a mode the
    // display does not report. The session runs long enough for the whole
    // walk because every step waits for the previous answer.
    bool display_mode = false;
    // verify only: send the two mid-session display-switch requests. The
    // weak-network check clears it because a switch needs the input permission
    // and that check runs without input.
    bool display_switch = true;
    // verify only: ask for the merged layout (kDisplayAll) instead of one
    // output, then check the union geometry and the no-op merge switch.
    bool merged = false;
    // verify only: run the loopback through an in-process weak-link relay
    // (delay, jitter, loss and a bandwidth bottleneck for a window) and
    // require the adaptive bitrate controller to cut and recover without
    // losing an access unit. The relay listens on --port and the host on
    // --port + 1.
    bool netem = false;
    // verify --netem: override the documented impairment profile. Negative
    // values keep the acceptance default, so 0 is still a valid override (a
    // loss-only probe wants no added jitter). A zero rate keeps the default
    // bottleneck. These exist to isolate one impairment at a time; the
    // defaults remain the acceptance profile.
    double netem_delay_ms = -1.0;
    double netem_jitter_ms = -1.0;
    double netem_loss_percent = -1.0;
    // Negative keeps the acceptance bottleneck; 0 disables the rate limit for
    // a loss-only probe.
    int netem_rate_kbps = -1;
    // verify only: upload a deterministic 300 KiB payload through CFIL and
    // check the host wrote it, byte for byte, into the receive directory.
    bool file_upload = false;
    // verify only: where the local host writes uploads. Set to a temporary
    // folder so the check never touches the operator's Downloads.
    std::string file_receive_dir;
    // verify only: send a deterministic file from the host to the viewer and
    // check the bytes the viewer received against the offered digest.
    bool file_download = false;
    // The file the host offers when --file-download is given; verify writes
    // it to a temporary folder before the session starts.
    std::string download_source;
    // verify only: offer a 1 MiB compressible .txt instead of the random
    // 300 KiB payload, then require the viewer to report a v2 block stream
    // whose wire bytes are far below the file size.
    bool file_compression = false;
    // verify only: list the host's receive directory through the browse
    // channel, walk into a subfolder, check that escapes are refused, then
    // download a seeded file and compare it byte for byte.
    bool file_browse = false;
    // connect only: request one file listing before a permission update and
    // require the same request to be refused after the host narrows the
    // session. This is the real-host counterpart to the in-process browse
    // probe, which cannot exercise a mid-session permission change.
    bool file_list_probe = false;
    // verify only: ask the host to relay a loopback TCP echo endpoint, push a
    // deterministic payload through it and require the same bytes back.
    bool port_forward = false;
    // verify only: the host keeps forwarding off and the viewer's request must
    // be refused without disturbing the session.
    bool port_forward_denied = false;
    // verify only: drive the viewer-side listener (PortForwardClient) against
    // the echo endpoint through a real local TCP connection.
    bool port_forward_local = false;
    // serve only: let viewers dial TCP targets through this host.
    bool allow_port_forward = false;
    // verify only: open a real ConPTY console on the in-process host, run a
    // command and require its output before the shell exits.
    bool terminal = false;
    // verify only: the host keeps terminals off and every request must be
    // refused without disturbing the session.
    bool terminal_denied = false;
    // serve only: let viewers open terminals on this host.
    bool allow_terminal = false;
    // verify only: list the host's cameras and, when the host has one, open it
    // and require hardware-encoded frames over CCAM before stopping it.
    bool camera = false;
    // verify only: the host keeps cameras off and every request must be
    // refused without disturbing the session.
    bool camera_denied = false;
    // serve only: let viewers list and open cameras on this host.
    bool allow_camera = false;
    // verify fills these with the echo endpoint it starts on 127.0.0.1.
    std::string forward_host;
    uint16_t forward_port = 0;
    // connect/verify: SHA-256 fingerprint to pin. verify fills it from the
    // server it starts when the option is absent.
    std::string fingerprint;
    // connect: accept any certificate. Development only, and never combined
    // with a pin.
    bool insecure = false;
    // serve: Hello must carry this token. connect: the token to send. verify:
    // shared by the local server and the receiver.
    std::string token;
    // serve --token auto: generate a token and print it. Cleared once the
    // token is resolved, so later code only sees the value.
    bool token_auto = false;
    // serve: let the same token serve later sessions instead of spending it
    // on the first accepted viewer.
    bool token_reuse = false;
    // serve: ask on stdin before letting a viewer in.
    bool approve = false;
    // serve: the permanent password Hello must carry. connect: the password to
    // send. An empty password with click/both mode asks for approval instead.
    std::string password;
    // serve: require this base32 TOTP secret in addition to the password.
    // connect: compute the current six-digit code from it, or send `totp`.
    std::string totp_secret;
    std::string totp;
    // connect: a managed host needs both a signed access ticket and the
    // Ed25519 seed named by that ticket, so the tool can produce the Hello
    // possession proof. The values are unpadded base64url.
    std::string access_ticket;
    std::string access_ticket_seed;
    std::vector<uint8_t> access_ticket_bytes;
    std::vector<uint8_t> access_ticket_key;
    // connect: additional signed tickets consumed at 20 s intervals. This
    // mirrors the GUI viewer's renewal cadence without embedding its account
    // lookup in the transport harness.
    std::vector<std::vector<uint8_t>> access_ticket_renewals;
    // connect: reference sent in Hello so the host's inbound audit records and
    // the viewer's own report can be merged. serve: JSONL spool the host
    // appends its inbound audit records to (the tunnel agent forwards them).
    std::string audit_ref;
    std::string audit_spool;
    // serve: access mode. Empty keeps the flag-derived default (click with
    // --approve, password with --password, token otherwise).
    chast::HostAuthMode auth_mode = chast::HostAuthMode::Both;
    bool auth_mode_set = false;
    double seconds = 0.0;
    bool seconds_set = false;
    double wait_seconds = 30.0;
    std::string save;
    // connect only: mux the received stream into this MP4 instead of dumping
    // the elementary stream. H.264 only, and no re-encode.
    std::string record;
    chast::CaptureConfig config;
    bool quiet = false;
};

bool parse_host_port(const std::string& text, std::string& host, uint16_t& port) {
    const size_t colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 == text.size()) {
        return false;
    }
    host = text.substr(0, colon);
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        host = host.substr(1, host.size() - 2);
    }
    unsigned long value = 0;
    try {
        value = std::stoul(text.substr(colon + 1));
    } catch (const std::exception&) {
        return false;
    }
    if (host.empty() || value == 0 || value > 65535) {
        return false;
    }
    port = static_cast<uint16_t>(value);
    return true;
}

bool parse_args(int argc, char** argv, Options& options) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: chast-quic serve|connect|verify [options]\n");
        return false;
    }
    options.mode = argv[1];
    if (options.mode != "serve" && options.mode != "connect" && options.mode != "verify") {
        std::fprintf(stderr, "unknown mode: %s (want serve, connect or verify)\n",
                     options.mode.c_str());
        return false;
    }
    try {
        for (int i = 2; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--port" && i + 1 < argc) {
                options.port = static_cast<uint16_t>(std::stoul(argv[++i]));
            } else if (arg == "--bind" && i + 1 < argc) {
                options.bind = argv[++i];
            } else if (arg == "--host" && i + 1 < argc) {
                options.host = argv[++i];
            } else if (arg == "--transport" && i + 1 < argc) {
                std::string value = argv[++i];
                std::transform(value.begin(), value.end(), value.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (value == "quic") {
                    value = "udp";
                } else if (value == "websocket") {
                    value = "ws";
                }
                if (value != "udp" && value != "tcp" && value != "ws") {
                    std::fprintf(stderr, "--transport wants udp, tcp or ws\n");
                    return false;
                }
                options.transport = value;
            } else if (arg == "--carrier" && i + 1 < argc) {
                options.carrier = argv[++i];
            } else if (arg == "--carrier-id" && i + 1 < argc) {
                options.carrier_host_id = argv[++i];
            } else if (arg == "--carrier-token" && i + 1 < argc) {
                options.carrier_token = argv[++i];
            } else if (arg == "--display" && i + 1 < argc) {
                const unsigned long value = std::stoul(argv[++i]);
                if (value >= chast::kMaxDisplayCount) {
                    std::fprintf(stderr, "display index %lu is past the %u-display limit\n",
                                 value, static_cast<unsigned>(chast::kMaxDisplayCount));
                    return false;
                }
                options.display = static_cast<size_t>(value);
                options.display_set = true;
            } else if (arg == "--codec" && i + 1 < argc) {
                const std::string value = argv[++i];
                if (value == "h264" || value == "avc") {
                    options.codec = chast::VideoCodec::H264;
                } else if (value == "hevc" || value == "h265") {
                    options.codec = chast::VideoCodec::Hevc;
                } else if (value == "av1") {
                    options.codec = chast::VideoCodec::Av1;
                } else if (value == "vp9") {
                    options.codec = chast::VideoCodec::Vp9;
                } else {
                    std::fprintf(stderr, "unknown codec: %s\n", value.c_str());
                    return false;
                }
            } else if (arg == "--chroma" && i + 1 < argc) {
                const std::string value = argv[++i];
                if (value == "420" || value == "4:2:0" || value == "yuv420") {
                    options.chroma = chast::VideoChroma::Yuv420;
                } else if (value == "444" || value == "4:4:4" || value == "yuv444") {
                    options.chroma = chast::VideoChroma::Yuv444;
                } else {
                    std::fprintf(stderr, "--chroma wants 420 or 444\n");
                    return false;
                }
                options.chroma_set = true;
            } else if (arg == "--encoder" && i + 1 < argc) {
                if (!chast::parse_encoder_backend(argv[++i], options.encoder)) {
                    std::fprintf(stderr,
                                 "--encoder wants auto, vpl, ffmpeg or software\n");
                    return false;
                }
                options.encoder_set = true;
            } else if (arg == "--bitrate" && i + 1 < argc) {
                options.bitrate_kbps = static_cast<UINT>(std::stoul(argv[++i]));
            } else if (arg == "--framerate" && i + 1 < argc) {
                options.framerate = static_cast<UINT>(std::stoul(argv[++i]));
            } else if (arg == "--quality" && i + 1 < argc) {
                options.quality = std::stof(argv[++i]);
            } else if (arg == "--keyframe-interval" && i + 1 < argc) {
                options.keyframe_ms = static_cast<UINT>(std::stoul(argv[++i]));
            } else if (arg == "--request-keyframe-ms" && i + 1 < argc) {
                options.keyframe_request_ms = static_cast<UINT>(std::stoul(argv[++i]));
            } else if (arg == "--seconds" && i + 1 < argc) {
                options.seconds = std::stod(argv[++i]);
                options.seconds_set = true;
            } else if (arg == "--wait" && i + 1 < argc) {
                options.wait_seconds = std::stod(argv[++i]);
            } else if (arg == "--save" && i + 1 < argc) {
                options.save = argv[++i];
            } else if (arg == "--record" && i + 1 < argc) {
                options.record = argv[++i];
            } else if (arg == "--input") {
                options.input = true;
            } else if (arg == "--clipboard") {
                options.clipboard = true;
            } else if (arg == "--audio") {
                options.audio = true;
            } else if (arg == "--audio-silence-gate-ms" && i + 1 < argc) {
                const unsigned long ms = std::stoul(argv[++i]);
                if (ms > 60000) {
                    std::fprintf(stderr, "--audio-silence-gate-ms wants 0..60000\n");
                    return false;
                }
                options.audio_silence_gate_ms = static_cast<uint32_t>(ms);
            } else if (arg == "--audio-stream") {
                options.audio = true;
                options.audio_stream = true;
            } else if (arg == "--play") {
                options.audio = true;
                options.play = true;
            } else if (arg == "--adaptive-jitter") {
                options.audio = true;
                options.play = true;
                options.adaptive_jitter = true;
            } else if (arg == "--mute-playback") {
                options.audio = true;
                options.play = true;
                options.mute_playback = true;
            } else if (arg == "--audio-playout-trace") {
                options.audio = true;
                options.play = true;
                options.audio_playout_trace = true;
            } else if (arg == "--adaptive-jitter-max-ms" && i + 1 < argc) {
                const unsigned long ms = std::stoul(argv[++i]);
                if (ms > 1000) {
                    std::fprintf(stderr, "--adaptive-jitter-max-ms wants 0..1000\n");
                    return false;
                }
                options.audio = true;
                options.play = true;
                options.adaptive_jitter = true;
                options.audio_jitter_max_ms = static_cast<int64_t>(ms);
            } else if (arg == "--adaptive-jitter-step-ms" && i + 1 < argc) {
                const unsigned long ms = std::stoul(argv[++i]);
                if (ms == 0 || ms > 500) {
                    std::fprintf(stderr, "--adaptive-jitter-step-ms wants 1..500\n");
                    return false;
                }
                options.audio = true;
                options.play = true;
                options.adaptive_jitter = true;
                options.audio_jitter_step_ms = static_cast<int64_t>(ms);
            } else if (arg == "--adaptive-jitter-window-ms" && i + 1 < argc) {
                const unsigned long ms = std::stoul(argv[++i]);
                if (ms < 100 || ms > 2000) {
                    std::fprintf(stderr, "--adaptive-jitter-window-ms wants 100..2000\n");
                    return false;
                }
                options.audio = true;
                options.play = true;
                options.adaptive_jitter = true;
                options.audio_jitter_window_ms = static_cast<int64_t>(ms);
            } else if (arg == "--audio-late-tolerance-ms" && i + 1 < argc) {
                const unsigned long ms = std::stoul(argv[++i]);
                if (ms > 100) {
                    std::fprintf(stderr, "--audio-late-tolerance-ms wants 0..100\n");
                    return false;
                }
                options.audio = true;
                options.play = true;
                options.audio_late_tolerance_ms = static_cast<uint32_t>(ms);
            } else if (arg == "--audio-keep-late-blocks") {
                options.audio = true;
                options.play = true;
                options.audio_keep_late_blocks = true;
            } else if (arg == "--audio-preserve-reanchor-queue") {
                options.audio = true;
                options.play = true;
                options.audio_preserve_reanchor_queue = true;
            } else if (arg == "--audio-reorder-wait-ms" && i + 1 < argc) {
                const unsigned long ms = std::stoul(argv[++i]);
                if (ms > 200) {
                    std::fprintf(stderr, "--audio-reorder-wait-ms wants 0..200\n");
                    return false;
                }
                options.audio = true;
                options.play = true;
                options.audio_reorder_wait_ms = static_cast<uint32_t>(ms);
            } else if (arg == "--audio-max-starved-ms" && i + 1 < argc) {
                const unsigned long ms = std::stoul(argv[++i]);
                if (ms > 60000) {
                    std::fprintf(stderr, "--audio-max-starved-ms wants 0..60000\n");
                    return false;
                }
                options.audio = true;
                options.play = true;
                options.audio_continuity_budget.max_starved_ms = ms;
            } else if (arg == "--audio-max-device-gap-ms" && i + 1 < argc) {
                const unsigned long ms = std::stoul(argv[++i]);
                if (ms > 60000) {
                    std::fprintf(stderr, "--audio-max-device-gap-ms wants 0..60000\n");
                    return false;
                }
                options.audio = true;
                options.play = true;
                options.audio_continuity_budget.max_device_gap_ms = ms;
            } else if (arg == "--audio-max-dropped-blocks" && i + 1 < argc) {
                const unsigned long blocks = std::stoul(argv[++i]);
                if (blocks > 1000000) {
                    std::fprintf(stderr, "--audio-max-dropped-blocks wants 0..1000000\n");
                    return false;
                }
                options.audio = true;
                options.play = true;
                options.audio_continuity_budget.max_dropped_blocks = blocks;
            } else if (arg == "--audio-max-abs-av-skew-ms" && i + 1 < argc) {
                const double ms = std::stod(argv[++i]);
                if (!std::isfinite(ms) || ms < 0.0 || ms > 10000.0) {
                    std::fprintf(stderr,
                                 "--audio-max-abs-av-skew-ms wants 0..10000\n");
                    return false;
                }
                options.audio = true;
                options.play = true;
                options.audio_continuity_budget.max_abs_av_skew_ms = ms;
            } else if (arg == "--audio-capture-anchor") {
                options.audio = true;
                options.play = true;
                options.audio_capture_anchor = true;
            } else if (arg == "--audio-lead-ms" && i + 1 < argc) {
                const unsigned long ms = std::stoul(argv[++i]);
                if (ms == 0 || ms > 500) {
                    std::fprintf(stderr, "--audio-lead-ms wants 1..500\n");
                    return false;
                }
                options.audio = true;
                options.play = true;
                options.audio_capture_anchor = true;
                options.audio_lead_ms = static_cast<uint32_t>(ms);
            } else if (arg == "--audio-drift-correction") {
                options.audio = true;
                options.play = true;
                options.audio_capture_anchor = true;
                options.audio_drift_correction = true;
            } else if (arg == "--audio-arrival-phase-correction") {
                options.audio = true;
                options.play = true;
                options.audio_arrival_phase_correction = true;
            } else if (arg == "--audio-render-buffer-ms" && i + 1 < argc) {
                const unsigned long ms = std::stoul(argv[++i]);
                if (ms < 10 || ms > 500) {
                    std::fprintf(stderr, "--audio-render-buffer-ms wants 10..500\n");
                    return false;
                }
                options.audio = true;
                options.play = true;
                options.audio_render_buffer_ms = static_cast<uint32_t>(ms);
            } else if (arg == "--audio-drift-ppm" && i + 1 < argc) {
                const long ppm = std::stol(argv[++i]);
                if (ppm == 0 || ppm < -5000 || ppm > 5000) {
                    std::fprintf(stderr, "--audio-drift-ppm wants -5000..5000, nonzero\n");
                    return false;
                }
                options.audio = true;
                options.play = true;
                options.audio_capture_anchor = true;
                options.audio_drift_ppm = static_cast<int>(ppm);
            } else if (arg == "--microphone") {
                options.microphone = true;
            } else if (arg == "--privacy") {
                options.privacy = true;
            } else if (arg == "--sas") {
                options.sas = true;
            } else if (arg == "--idle-disconnect") {
                options.idle_disconnect = true;
            } else if (arg == "--annotation-overlay") {
                options.annotation_overlay = true;
            } else if (arg == "--stream-options") {
                options.stream_options = true;
            } else if (arg == "--send-clipboard" && i + 1 < argc) {
                options.send_clipboard = argv[++i];
                options.clipboard = true;
            } else if (arg == "--input-dry-run") {
                options.input = true;
                options.input_dry_run = true;
            } else if (arg == "--dump-input") {
                options.dump_input = true;
            } else if (arg == "--reannounce") {
                options.reannounce = true;
            } else if (arg == "--input-real") {
                options.input = true;
                options.input_real = true;
            } else if (arg == "--display-mode") {
                options.display_mode = true;
            } else if (arg == "--merged") {
                options.merged = true;
            } else if (arg == "--netem") {
                options.netem = true;
            } else if (arg == "--netem-delay-ms" && i + 1 < argc) {
                options.netem = true;
                options.netem_delay_ms = std::stod(argv[++i]);
            } else if (arg == "--netem-jitter-ms" && i + 1 < argc) {
                options.netem = true;
                options.netem_jitter_ms = std::stod(argv[++i]);
            } else if (arg == "--netem-loss-percent" && i + 1 < argc) {
                options.netem = true;
                options.netem_loss_percent = std::stod(argv[++i]);
            } else if (arg == "--netem-rate-kbps" && i + 1 < argc) {
                options.netem = true;
                options.netem_rate_kbps = std::stoi(argv[++i]);
            } else if (arg == "--file-upload") {
                options.file_upload = true;
            } else if (arg == "--file-download") {
                options.file_download = true;
            } else if (arg == "--file-compression") {
                options.file_compression = true;
            } else if (arg == "--file-browse") {
                options.file_browse = true;
            } else if (arg == "--file-list-probe") {
                options.file_list_probe = true;
            } else if (arg == "--port-forward") {
                options.port_forward = true;
            } else if (arg == "--port-forward-denied") {
                options.port_forward_denied = true;
            } else if (arg == "--port-forward-local") {
                options.port_forward_local = true;
            } else if (arg == "--allow-port-forward") {
                options.allow_port_forward = true;
            } else if (arg == "--terminal") {
                options.terminal = true;
            } else if (arg == "--terminal-denied") {
                options.terminal_denied = true;
            } else if (arg == "--allow-terminal") {
                options.allow_terminal = true;
            } else if (arg == "--camera") {
                options.camera = true;
            } else if (arg == "--camera-denied") {
                options.camera_denied = true;
            } else if (arg == "--allow-camera") {
                options.allow_camera = true;
            } else if (arg == "--fingerprint" && i + 1 < argc) {
                options.fingerprint = argv[++i];
            } else if (arg == "--insecure") {
                options.insecure = true;
            } else if (arg == "--token" && i + 1 < argc) {
                const std::string value = argv[++i];
                if (value == "auto") {
                    options.token_auto = true;
                } else {
                    options.token = value;
                }
            } else if (arg == "--token-reuse") {
                options.token_reuse = true;
            } else if (arg == "--approve") {
                options.approve = true;
            } else if (arg == "--password" && i + 1 < argc) {
                options.password = argv[++i];
            } else if (arg == "--totp" && i + 1 < argc) {
                options.totp = argv[++i];
            } else if (arg == "--totp-secret" && i + 1 < argc) {
                options.totp_secret = argv[++i];
            } else if (arg == "--access-ticket" && i + 1 < argc) {
                options.access_ticket = argv[++i];
            } else if (arg == "--access-ticket-seed" && i + 1 < argc) {
                options.access_ticket_seed = argv[++i];
            } else if (arg == "--access-ticket-renewal" && i + 1 < argc) {
                std::vector<uint8_t> renewal;
                if (!chast::decode_ticket_base64url(argv[++i], &renewal) || renewal.empty()) {
                    std::fprintf(stderr,
                                 "--access-ticket-renewal is not unpadded base64url\n");
                    return false;
                }
                options.access_ticket_renewals.push_back(std::move(renewal));
            } else if (arg == "--audit-ref" && i + 1 < argc) {
                options.audit_ref = argv[++i];
            } else if (arg == "--audit-spool" && i + 1 < argc) {
                options.audit_spool = argv[++i];
            } else if (arg == "--auth-mode" && i + 1 < argc) {
                const std::string value = argv[++i];
                if (!chast::parse_auth_mode(value, options.auth_mode)) {
                    std::fprintf(stderr, "--auth-mode wants password, click or both\n");
                    return false;
                }
                options.auth_mode_set = true;
            } else if (arg == "--no-hdr") {
                options.config.want_hdr = false;
            } else if (arg == "--resolution" && i + 1 < argc) {
                const unsigned long value = std::stoul(argv[++i]);
                if (value < 1 || value > 100) {
                    std::fprintf(stderr, "--resolution wants 1..100 percent\n");
                    return false;
                }
                options.resolution = static_cast<uint32_t>(value);
            } else if (arg == "--no-cursor") {
                options.config.capture_cursor = false;
            } else if (arg == "--quiet") {
                options.quiet = true;
            } else {
                std::fprintf(stderr, "unknown argument: %s\n", arg.c_str());
                return false;
            }
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "invalid argument value: %s\n", e.what());
        return false;
    }
    // The hardware encoder consumes NV12 and nothing else.
    options.config.nv12.enabled = true;
    options.config.nv12.colorimetry = chast::Nv12Colorimetry::Bt601Limited;
    if (!options.seconds_set) {
        // serve and verify need an end; connect follows the server's FIN.
        options.seconds = options.mode == "connect" ? 0.0 : 5.0;
    }
    if (options.token.size() > chast::kMaxAccessTokenLength) {
        std::fprintf(stderr, "--token is longer than %u bytes\n",
                     static_cast<unsigned>(chast::kMaxAccessTokenLength));
        return false;
    }
    if (options.access_ticket.empty() != options.access_ticket_seed.empty()) {
        std::fprintf(stderr, "--access-ticket and --access-ticket-seed go together\n");
        return false;
    }
    if (!options.access_ticket_renewals.empty() && options.access_ticket.empty()) {
        std::fprintf(stderr,
                     "--access-ticket-renewal needs --access-ticket and --access-ticket-seed\n");
        return false;
    }
    if (!options.access_ticket.empty()) {
        if (options.mode != "connect") {
            std::fprintf(stderr, "--access-ticket only applies to connect\n");
            return false;
        }
        if (!chast::decode_ticket_base64url(options.access_ticket,
                                            &options.access_ticket_bytes) ||
            options.access_ticket_bytes.empty()) {
            std::fprintf(stderr, "--access-ticket is not unpadded base64url\n");
            return false;
        }
        if (!chast::decode_ticket_base64url(options.access_ticket_seed,
                                            &options.access_ticket_key) ||
            options.access_ticket_key.size() != 32) {
            std::fprintf(stderr, "--access-ticket-seed must be a 32-byte base64url Ed25519 seed\n");
            return false;
        }
    }
    if (options.transport != "udp" && options.mode == "serve") {
        std::fprintf(stderr, "--transport only applies to connect and verify; "
                             "serve always listens on UDP and the carrier\n");
        return false;
    }
    if (!options.carrier.empty()) {
        if (options.transport == "udp") {
            std::fprintf(stderr, "--carrier needs --transport tcp or ws\n");
            return false;
        }
        std::string carrier_host;
        uint16_t carrier_port = 0;
        if (!parse_host_port(options.carrier, carrier_host, carrier_port)) {
            std::fprintf(stderr, "--carrier wants host:port\n");
            return false;
        }
    }
    if (options.transport != "udp" && options.carrier.empty() &&
        (options.port == 0 || options.port == 65535)) {
        std::fprintf(stderr, "--transport %s needs --carrier <host:port> because "
                             "port %u has no port + 1\n",
                     options.transport.c_str(), static_cast<unsigned>(options.port));
        return false;
    }
    if (!options.carrier_host_id.empty() || !options.carrier_token.empty()) {
        if (options.mode == "serve") {
            std::fprintf(stderr, "--carrier-id and --carrier-token select a host on a "
                                 "shared carrier and only apply to connect and verify\n");
            return false;
        }
        if (options.carrier_host_id.empty() || options.carrier_token.empty()) {
            std::fprintf(stderr, "--carrier-id and --carrier-token go together\n");
            return false;
        }
        if (options.transport == "udp") {
            std::fprintf(stderr, "--carrier-id needs --transport tcp or ws\n");
            return false;
        }
        if (options.carrier.empty()) {
            std::fprintf(stderr, "--carrier-id needs --carrier <host:port>: a shared "
                                 "carrier has no fixed port + 1\n");
            return false;
        }
    }
    if ((options.token_reuse || options.approve) && options.mode != "serve") {
        std::fprintf(stderr, "--token-reuse and --approve only apply to serve\n");
        return false;
    }
    if (options.resolution != 0 && options.mode == "connect") {
        std::fprintf(stderr, "--resolution only applies to serve and verify\n");
        return false;
    }
    if (options.encoder_set && options.mode == "connect") {
        std::fprintf(stderr, "--encoder only applies to serve and verify\n");
        return false;
    }
    // Recording is a viewer-side concern: connect keeps the MP4, verify probes
    // it. The sending side has nothing to mux.
    if (!options.record.empty() && options.mode != "connect" && options.mode != "verify") {
        std::fprintf(stderr, "--record only applies to connect and verify\n");
        return false;
    }
    if (options.file_upload && options.mode != "verify") {
        std::fprintf(stderr, "--file-upload only applies to verify\n");
        return false;
    }
    if (options.file_download && options.mode != "verify") {
        std::fprintf(stderr, "--file-download only applies to verify\n");
        return false;
    }
    if (options.file_compression && !options.file_download) {
        std::fprintf(stderr, "--file-compression extends --file-download; add both\n");
        return false;
    }
    if (options.file_browse && options.mode != "verify") {
        std::fprintf(stderr, "--file-browse only applies to verify\n");
        return false;
    }
    if (options.file_list_probe && options.mode != "connect") {
        std::fprintf(stderr, "--file-list-probe only applies to connect\n");
        return false;
    }
    if (options.file_browse && (options.file_upload || options.file_download)) {
        // The browse probe owns the receive directory and the transfer queue;
        // combining it with the other file probes would make the listings and
        // the offer they expect ambiguous.
        std::fprintf(stderr,
                     "--file-browse runs its own listing and download; do not combine "
                     "it with --file-upload or --file-download\n");
        return false;
    }
    if (options.port_forward && options.mode != "verify") {
        std::fprintf(stderr, "--port-forward only applies to verify\n");
        return false;
    }
    if (options.port_forward_denied && options.mode != "verify") {
        std::fprintf(stderr, "--port-forward-denied only applies to verify\n");
        return false;
    }
    if (options.port_forward_local && options.mode != "verify") {
        std::fprintf(stderr, "--port-forward-local only applies to verify\n");
        return false;
    }
    if (options.port_forward && options.port_forward_denied) {
        std::fprintf(stderr, "--port-forward and --port-forward-denied are exclusive\n");
        return false;
    }
    if (options.port_forward_local && (options.port_forward || options.port_forward_denied)) {
        std::fprintf(stderr, "--port-forward-local runs its own probe and cannot be combined\n");
        return false;
    }
    if (options.allow_port_forward && options.mode != "serve") {
        std::fprintf(stderr, "--allow-port-forward only applies to serve\n");
        return false;
    }
    if (options.terminal && options.mode != "verify") {
        std::fprintf(stderr, "--terminal only applies to verify\n");
        return false;
    }
    if (options.terminal_denied && options.mode != "verify") {
        std::fprintf(stderr, "--terminal-denied only applies to verify\n");
        return false;
    }
    if (options.terminal && options.terminal_denied) {
        std::fprintf(stderr, "--terminal and --terminal-denied are exclusive\n");
        return false;
    }
    if (options.allow_terminal && options.mode != "serve") {
        std::fprintf(stderr, "--allow-terminal only applies to serve\n");
        return false;
    }
    if (options.camera && options.mode != "verify") {
        std::fprintf(stderr, "--camera only applies to verify\n");
        return false;
    }
    if (options.camera_denied && options.mode != "verify") {
        std::fprintf(stderr, "--camera-denied only applies to verify\n");
        return false;
    }
    if (options.camera && options.camera_denied) {
        std::fprintf(stderr, "--camera and --camera-denied are exclusive\n");
        return false;
    }
    if (options.allow_camera && options.mode != "serve") {
        std::fprintf(stderr, "--allow-camera only applies to serve\n");
        return false;
    }
    if (options.microphone && options.mode != "verify") {
        std::fprintf(stderr, "--microphone only applies to verify\n");
        return false;
    }
    if (options.privacy && options.mode != "verify") {
        std::fprintf(stderr, "--privacy only applies to verify\n");
        return false;
    }
    if (options.sas && options.mode != "verify") {
        std::fprintf(stderr, "--sas only applies to verify\n");
        return false;
    }
    if (options.idle_disconnect && options.mode != "verify") {
        std::fprintf(stderr, "--idle-disconnect only applies to verify\n");
        return false;
    }
    if (options.stream_options && options.mode != "verify") {
        std::fprintf(stderr, "--stream-options only applies to verify\n");
        return false;
    }
    if (options.merged && options.mode != "verify") {
        std::fprintf(stderr, "--merged only applies to verify\n");
        return false;
    }
    if (options.merged && options.display_set) {
        std::fprintf(stderr, "--merged asks for every output; do not also give --display\n");
        return false;
    }
    if (options.merged && options.display_mode) {
        std::fprintf(stderr, "--merged and --display-mode are mutually exclusive\n");
        return false;
    }
    if (options.netem) {
        if (options.mode != "verify") {
            std::fprintf(stderr, "--netem only applies to verify\n");
            return false;
        }
        if (options.transport != "udp") {
            std::fprintf(stderr, "--netem relays QUIC datagrams over UDP; do not combine it "
                                 "with --transport %s\n", options.transport.c_str());
            return false;
        }
        if (options.port == 0 || options.port >= 65535) {
            std::fprintf(stderr, "--netem needs --port with a free port + 1\n");
            return false;
        }
        const bool extra_probe =
            options.merged || options.display_mode || options.stream_options ||
            options.file_upload || options.file_download || options.file_browse ||
            options.port_forward || options.port_forward_denied || options.port_forward_local ||
            options.terminal || options.terminal_denied || options.camera ||
            options.camera_denied || options.microphone || options.privacy || options.sas ||
            options.input_real || !options.record.empty() || !options.carrier.empty();
        if (extra_probe) {
            std::fprintf(stderr,
                         "--netem runs the focused video loopback; do not combine it with "
                         "other probes, --record or --carrier\n");
            return false;
        }
    }
    if (!options.send_clipboard.empty()) {
        if (options.mode != "connect") {
            std::fprintf(stderr, "--send-clipboard only applies to connect\n");
            return false;
        }
        if (!chast::valid_clipboard_text(options.send_clipboard)) {
            std::fprintf(stderr, "--send-clipboard wants 1..256 KiB of valid UTF-8\n");
            return false;
        }
    }
    if (!options.password.empty() && options.mode == "verify") {
        std::fprintf(stderr, "--password only applies to serve and connect\n");
        return false;
    }
    if (!options.totp.empty() && options.mode != "connect") {
        std::fprintf(stderr, "--totp only applies to connect\n");
        return false;
    }
    if (!options.totp.empty() && !options.totp_secret.empty()) {
        std::fprintf(stderr, "pass either --totp or --totp-secret, not both\n");
        return false;
    }
    if (!options.totp_secret.empty() && options.mode == "verify") {
        std::fprintf(stderr, "--totp-secret only applies to serve and connect\n");
        return false;
    }
    if (!options.totp_secret.empty()) {
        std::vector<uint8_t> key;
        if (!chast::parse_totp_secret(options.totp_secret, key)) {
            std::fprintf(stderr, "--totp-secret is not base32\n");
            return false;
        }
    }
    if (!options.totp.empty() &&
        (options.totp.size() != 6 ||
         !std::all_of(options.totp.begin(), options.totp.end(),
                      [](char c) { return c >= '0' && c <= '9'; }))) {
        std::fprintf(stderr, "--totp wants the six-digit code\n");
        return false;
    }
    if (!options.audit_ref.empty()) {
        if (options.mode != "connect") {
            std::fprintf(stderr, "--audit-ref only applies to connect\n");
            return false;
        }
        if (!chast::valid_audit_ref(options.audit_ref)) {
            std::fprintf(stderr, "--audit-ref wants 8 to 64 lowercase hex digits\n");
            return false;
        }
    }
    if (!options.audit_spool.empty() && options.mode != "serve") {
        std::fprintf(stderr, "--audit-spool only applies to serve\n");
        return false;
    }
    if (options.auth_mode_set && options.mode != "serve") {
        std::fprintf(stderr, "--auth-mode only applies to serve\n");
        return false;
    }
    if (options.auth_mode_set && options.auth_mode != chast::HostAuthMode::Password &&
        !options.approve) {
        std::fprintf(stderr, "--auth-mode %s needs --approve to answer the prompt\n",
                     chast::auth_mode_name(options.auth_mode));
        return false;
    }
    if (options.chroma_set && options.mode == "serve") {
        std::fprintf(stderr,
                     "--chroma is the viewer's preference; pass it to connect or verify\n");
        return false;
    }
    if (options.chroma == chast::VideoChroma::Yuv444 &&
        options.codec != chast::VideoCodec::Vp9) {
        std::fprintf(stderr,
                     "--chroma 444 needs --codec vp9; the other encoders are 4:2:0 only\n");
        return false;
    }
    return true;
}

// Eight characters from a 32-symbol alphabet: about 40 bits, which is far
// beyond online guessing for a single one-time token, and short enough to read
// aloud or type on a phone.
std::string generate_token() {
    static constexpr char kAlphabet[] = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    std::random_device random;
    std::string token;
    token.reserve(8);
    for (int i = 0; i < 8; ++i) {
        token.push_back(kAlphabet[random() % (sizeof(kAlphabet) - 1)]);
    }
    return token;
}

struct ServerReady {
    bool ok = false;
    std::string fingerprint;
};

int64_t steady_clock_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct SenderStats {
    uint64_t frames = 0;
    uint64_t encoded = 0;
    uint64_t keyframes = 0;
    uint64_t bytes = 0;
    uint64_t pointer_only = 0;
    uint64_t repeats = 0;
    uint64_t send_errors = 0;
    // Encoded picture size from the last announcement, and the captured
    // desktop size it was scaled from.
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t source_width = 0;
    uint32_t source_height = 0;
    uint32_t resolution_percent = 100;
    uint64_t resolution_changes = 0;
    int32_t origin_x = 0;
    int32_t origin_y = 0;
    chast::VideoCodec codec = chast::VideoCodec::H264;
    chast::VideoChroma chroma = chast::VideoChroma::Yuv420;
    std::string encoder;
    std::string save_path;
    // Files the host finalized (digest verified, renamed into place), in the
    // order it reported them, and where the last one landed.
    uint64_t files_received = 0;
    uint64_t file_bytes_received = 0;
    std::vector<std::string> received_file_paths;
    // Host-to-viewer probe (verify --file-download): what HostServer counted
    // for the file it offered, and whether the queue accepted it.
    uint64_t files_sent = 0;
    uint64_t file_bytes_sent = 0;
    uint64_t file_send_failures = 0;
    bool download_queued = false;
    std::string error;
    bool client_connected = false;
    bool peer_left = false;
    bool stats_received = false;
    chast::ClientStats peer;
    // Input events the server observed, in order, plus the injector's
    // counters. Empty unless --input was given.
    std::vector<chast::InputEvent> input_events;
    chast::InputStats input_stats;
    uint64_t input_releases = 0;
    bool input_enabled = false;
    // Clipboard texts the server sent and received, plus the gate it
    // announced. The counts are assigned from HostServerStats.
    uint64_t clipboard_sent = 0;
    uint64_t clipboard_received = 0;
    bool clipboard_enabled = false;
    // Chat lines the host sent and received (verify's built-in exchange), and
    // composed text blocks accepted for injection.
    uint64_t chat_sent = 0;
    uint64_t chat_received = 0;
    uint64_t text_received = 0;
    bool chat_greeting_queued = false;
    // Audio format the host announced, whether it stayed active, and the
    // HostServer counters for packets it handed to the transport.
    chast::AudioInfo audio_info;
    bool audio_announced = false;
    bool audio_active = false;
    uint64_t audio_packets = 0;
    uint64_t audio_bytes = 0;
    uint64_t audio_dropped = 0;
    uint64_t audio_capture_dropped = 0;
    uint64_t audio_send_dropped = 0;
    uint64_t audio_stale_dropped = 0;
    uint64_t audio_max_submit_gap_ms = 0;
    uint64_t audio_max_capture_age_ms = 0;
    uint64_t audio_datagrams_framed = 0;
    uint64_t audio_datagram_submit_to_framed_us = 0;
    uint64_t audio_datagram_max_submit_to_framed_us = 0;
    uint64_t audio_datagram_submit_to_framed_over_100ms = 0;
    size_t audio_datagrams_pending = 0;
    uint64_t audio_errors = 0;
    uint64_t audio_capture_recoveries = 0;
    uint64_t audio_gate_transitions = 0;
    bool audio_recovering = false;
    // Viewer microphone (verify --microphone). What the host announced, the
    // CMIC streams it accepted, the packets it decoded, and the PCM its
    // injected player recorded for the tone checks.
    bool microphone_enabled = false;
    bool microphone_active = false;
    uint64_t microphone_streams = 0;
    uint64_t microphone_packets = 0;
    uint64_t microphone_bytes = 0;
    uint64_t microphone_frames = 0;
    uint64_t microphone_errors = 0;
    uint64_t microphone_underruns = 0;
    MicrophoneRecorder::Result microphone_recording;
    // Privacy mode (verify --privacy): changes the host applied and whether
    // the overlay was still up when the session ended. Both requests in the
    // probe are counted, so two changes prove the on and off were applied.
    uint64_t privacy_mode_changes = 0;
    bool privacy_mode_active = false;
    // SAS requests the host handled (verify --sas) and the answers it refused.
    uint64_t sas_requests = 0;
    uint64_t sas_failures = 0;
    // Viewer picture preferences the host handled (verify --stream-options):
    // every request, the ones that changed the running stream, and refusals.
    uint64_t stream_option_requests = 0;
    uint64_t stream_option_changes = 0;
    uint64_t stream_option_failures = 0;
    // CursorUpdates the server sent (shapes carrying a sprite included).
    uint64_t cursor_sent = 0;
    std::vector<chast::DisplayDescription> displays;
    // What Hello asked for (kDisplayAuto when the client left it to the
    // server) and the index the capturer actually used.
    uint16_t requested_display = chast::kDisplayAuto;
    size_t display_index = 0;
    // Display switches the host accepted and refused during the session.
    uint64_t display_switches = 0;
    uint64_t display_switch_failures = 0;
    // True when the running stream is the merged union of the outputs.
    bool display_merged = false;
    // Display mode changes the host applied (accepted requests, including a
    // no-op for the running mode) and refused.
    uint64_t display_mode_changes = 0;
    uint64_t display_mode_failures = 0;
    // StreamInfo messages this server sent.
    uint64_t stream_updates_sent = 0;
    // Adaptive bitrate telemetry: the encoder's current target (the video
    // budget after the audio reserve, or the setting when audio is off), the
    // frame rate the ladder picked, how often the controller changed it, and
    // the transport RTT the controller sampled.
    uint32_t target_bitrate = 0;
    uint32_t abr_lowest_target = 0;
    uint32_t framerate = 0;
    uint64_t abr_changes = 0;
    uint64_t video_receipts = 0;
    double video_delivery_ms = 0.0;
    double video_pending_ms = 0.0;
    chast::VideoIdrSendStats video_idr_send;
    double rtt_ms = 0.0;
    double send_kbps = 0.0;
    // SHA-256 identity the server presents (uppercase hex).
    std::string fingerprint;
    bool ok = false;
};

struct IdrArrivalSample {
    uint64_t sequence = 0;
    uint64_t payload_bytes = 0;
    uint64_t arrival_steady_us = 0;
};

struct ReceiverStats {
    uint64_t received = 0;
    uint64_t decoded = 0;
    uint64_t keyframes = 0;
    uint64_t bytes = 0;
    uint64_t crc_errors = 0;
    uint64_t decode_errors = 0;
    uint64_t gaps = 0;
    uint64_t protocol_errors = 0;
    uint64_t digest = chast::kFrameDigestSeed;
    // Decoded picture size, plus the source size the last announcement
    // described (the captured desktop, which pointer input uses). The HelloAck
    // picture size is kept separately: a session starts at full resolution,
    // so it must equal the source size.
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t source_width = 0;
    uint32_t source_height = 0;
    uint32_t hello_width = 0;
    uint32_t hello_height = 0;
    int32_t origin_x = 0;
    int32_t origin_y = 0;
    chast::VideoCodec codec = chast::VideoCodec::H264;
    chast::VideoChroma chroma = chast::VideoChroma::Yuv420;
    // verify replays the received access units with a fresh decoder. VP9 has
    // no Annex B delimiter, so the receiver keeps the units it saw instead of
    // re-splitting the saved file.
    std::vector<chast_tools::AccessUnit> replay_units;
    std::string decoder;
    // "udp" for a direct QUIC session, otherwise the carrier that tunneled it.
    std::string transport = "udp";
    std::string error;
    bool ok = false;
    // Events this receiver sent, and whether the HelloAck allowed them.
    std::vector<chast::InputEvent> input_sent;
    bool input_enabled = false;
    uint64_t input_errors = 0;
    chast::PermissionMask permissions = 0;
    uint64_t permission_updates = 0;
    // The host's desktop reports: a clean loopback stays on Default.
    uint64_t desktop_states = 0;
    chast::DesktopKind desktop_kind = chast::DesktopKind::Default;
    // Clipboard items this receiver sent and every rich item it received.
    uint64_t clipboard_sent = 0;
    uint64_t clipboard_received = 0;
    uint64_t clipboard_errors = 0;
    bool clipboard_enabled = false;
    // Chat probe: the lines the viewer sent and received, and any transport
    // refusal. The host's side is recorded in ChatProbe. The composed text
    // block reuses the same probe but has its own counters.
    bool chat_probe = false;
    uint64_t chat_sent = 0;
    uint64_t chat_received = 0;
    uint64_t chat_errors = 0;
    std::vector<std::string> chat_texts;
    uint64_t text_sent = 0;
    uint64_t text_errors = 0;
    // The verify probe first injects a CCLB blob whose declared size is past
    // the protocol limit, then sends a valid item to prove the session is
    // still alive and old content was kept.
    bool clipboard_over_limit_sent = false;
    bool clipboard_followup_sent = false;
    std::vector<chast::ClipboardContent> clipboard_contents;
    // File upload probe (verify --file-upload): every offer, the host's answer
    // and the final result, in order, plus the bytes streamed and any
    // unexpected protocol state.
    bool file_probe = false;
    uint64_t file_offers_sent = 0;
    uint64_t file_answers = 0;
    std::vector<chast::FileCode> file_answer_codes;
    std::vector<uint64_t> file_answer_offsets;
    std::vector<std::string> file_answer_reasons;
    uint64_t file_bytes_sent = 0;
    uint64_t file_results = 0;
    std::vector<chast::FileCode> file_result_codes;
    std::vector<uint64_t> file_result_received;
    std::vector<std::string> file_result_reasons;
    uint64_t file_errors = 0;
    // Host-to-viewer probe (verify --file-download): the offer the viewer
    // accepted, the bytes it collected and whether they matched the digest.
    bool download_probe = false;
    uint64_t download_offers = 0;
    uint64_t download_bytes = 0;
    bool download_compressed = false;
    uint64_t download_wire_bytes = 0;
    bool download_finished = false;
    bool download_ok = false;
    std::string download_error;
    // Browse probe (verify --file-browse): the listings the viewer read, the
    // negative answers for paths outside the shared folder, and the download
    // it compared with the seeded payload.
    bool browse_probe = false;
    uint64_t browse_root_entries = 0;
    uint64_t browse_nested_entries = 0;
    bool browse_hidden_ok = false;
    bool browse_list_ok = false;
    bool browse_negative_ok = false;
    bool browse_download_ok = false;
    bool browse_upload_ok = false;
    bool browse_folder_ok = false;
    bool browse_rename_ok = false;
    bool browse_remove_ok = false;
    uint64_t browse_bytes = 0;
    std::string browse_error;
    // Port forward probe (verify --port-forward): the host's answer to the
    // target, the bytes pushed and echoed back through the real TCP relay,
    // and the first failure.
    bool port_forward_probe = false;
    // verify --port-forward-denied: the host kept forwarding off, so the
    // viewer's request must be refused and the session must keep working.
    bool port_forward_denied = false;
    bool forward_denied_ok = false;
    // verify --port-forward-local: the viewer-side listener forwarded a real
    // local TCP connection through the host and got the payload back.
    bool port_forward_local_probe = false;
    bool forward_local_ok = false;
    uint16_t forward_local_port = 0;
    uint64_t forward_local_bytes = 0;
    std::string forward_local_error;
    // Terminal probe (verify --terminal): the host's answer, the console bytes
    // the viewer received, whether the marker came back and how the shell
    // ended.
    bool terminal_probe = false;
    bool terminal_denied = false;
    bool terminal_denied_ok = false;
    bool terminal_marker_ok = false;
    chast::TerminalCode terminal_code = chast::TerminalCode::Ok;
    chast::TerminalCode terminal_stop_code = chast::TerminalCode::Cancelled;
    std::string terminal_reason;
    std::string terminal_stop_reason;
    uint64_t terminal_output_bytes = 0;
    std::string terminal_error;
    // Camera probe (verify --camera): the list answer, the camera that was
    // opened, frames received over CCAM, and how the stop ended.
    bool camera_probe = false;
    bool camera_denied = false;
    bool camera_denied_ok = false;
    bool camera_list_ok = false;
    bool camera_stop_ok = false;
    uint64_t camera_count = 0;
    uint16_t camera_id = 0;
    uint64_t camera_frames = 0;
    uint64_t camera_bytes = 0;
    uint32_t camera_width = 0;
    uint32_t camera_height = 0;
    std::string camera_error;
    chast::PortForwardCode forward_code = chast::PortForwardCode::Ok;
    std::string forward_reason;
    uint64_t forward_bytes_sent = 0;
    uint64_t forward_bytes_received = 0;
    bool forward_echo_ok = false;
    std::string forward_error;
    // Audio the viewer received and decoded: announced format, packet and
    // byte counts, sequence/CRC/decode errors, decoded sample count and the
    // RMS of the decoded PCM (the tone-energy check).
    chast::AudioInfo audio_info;
    bool audio_announced = false;
    bool audio_finished = false;
    // v35 transport the host picked: QUIC DATAGRAM frames or the reliable
    // audio stream. Datagrams may be lost or reordered, so the counters below
    // separate real losses (forward sequence jumps) from reordering.
    bool audio_datagram = false;
    uint64_t audio_received = 0;
    uint64_t audio_bytes = 0;
    uint64_t audio_gaps = 0;
    uint64_t audio_reordered = 0;
    uint64_t audio_missing = 0;
    uint64_t audio_concealed = 0;
    uint64_t audio_crc_errors = 0;
    uint64_t audio_decode_errors = 0;
    uint64_t audio_protocol_errors = 0;
    uint64_t audio_samples = 0;
    double audio_energy = 0.0;
    uint64_t audio_energy_values = 0;
    double audio_rms = 0.0;
    double audio_seconds = 0.0;
    double elapsed_seconds = 0.0;
    // Only with --play: what the WASAPI renderer actually did.
    uint64_t audio_played = 0;
    uint64_t audio_underruns = 0;
    uint64_t audio_starved_ms = 0;
    uint64_t audio_device_starved_ms = 0;
    uint64_t audio_device_max_gap_ms = 0;
    uint64_t audio_player_input_max_gap_ms = 0;
    uint64_t audio_player_input_to_render_max_ms = 0;
    uint64_t audio_render_wake_max_gap_ms = 0;
    uint64_t audio_late_drops = 0;
    uint64_t audio_tolerated_late_blocks = 0;
    uint64_t audio_overflow_drops = 0;
    uint64_t audio_reanchor_dropped_blocks = 0;
    uint64_t audio_reanchor_dropped_ms = 0;
    chast::AudioReceiveStats audio_receive;
    uint64_t audio_poll_gap_max_us = 0;
    uint64_t audio_decode_push_max_us = 0;
    uint64_t video_decode_max_us = 0;
    uint64_t audio_player_drops = 0;
    uint64_t audio_player_recoveries = 0;
    uint64_t audio_render_failures = 0;
    uint64_t audio_stalled_recoveries = 0;
    uint64_t audio_device_change_recoveries = 0;
    chast::AudioRecoveryCause audio_last_recovery_cause = chast::AudioRecoveryCause::None;
    int32_t audio_last_recovery_hresult = 0;
    uint64_t audio_recovery_open_failures = 0;
    std::vector<chast::AudioTimingEvent> audio_timing_events;
    uint32_t audio_buffer_ms = 0;
    uint32_t audio_endpoint_buffer_ms = 0;
    bool audio_shared_low_latency = false;
    int32_t audio_shared_low_latency_result = 0;
    uint32_t audio_engine_period_us = 0;
    uint32_t audio_stream_latency_us = 0;
    // Earliest/latest (scheduled - arrival) seen by the player since its last
    // anchor. Positive maximum means the anchor carried avoidable delay.
    int64_t audio_slack_min_ms = 0;
    int64_t audio_slack_max_ms = 0;
    double audio_slack_avg_ms = 0.0;
    uint64_t audio_slack_early = 0;
    uint64_t audio_slack_late = 0;
    // Extra playout lead the adaptive controller added and its adjustments.
    uint32_t audio_jitter_ms = 0;
    uint64_t audio_jitter_raises = 0;
    uint64_t audio_jitter_decays = 0;
    // Cumulative offset the drift controller applied (positive: earlier) and
    // its step count.
    int64_t audio_drift_ms = 0;
    uint64_t audio_drift_corrections = 0;
    // How much the startup anchor gather moved playback earlier.
    int64_t audio_anchor_shift_ms = 0;
    // Host-clock audio playout latency (capture to scheduled render) and the
    // A/V skew against the last frame age. Negative until a block has played
    // and LatencyReply supplied an offset; a positive skew means audio reaches
    // the viewer later than video captured at the same moment.
    double audio_playout_ms = -1.0;
    double av_skew_ms = -1.0;
    bool av_skew_available = false;
    std::string audio_player_error;
    // Microphone uplink probe (verify --microphone): the host grant, the CMIC
    // stream the viewer opened and closed, and the packets it handed to the
    // transport. Send errors are separated from intentional drops.
    bool microphone_announced = false;
    bool microphone_started = false;
    bool microphone_stopped = false;
    chast::AudioInfo microphone_info;
    uint64_t microphone_packets = 0;
    uint64_t microphone_bytes = 0;
    uint64_t microphone_dropped = 0;
    uint64_t microphone_send_errors = 0;
    // Privacy mode probe (verify --privacy): the two answers, the luma of the
    // last frame before the overlay went up and of the frames captured while
    // it was up, and how many frames arrived after it came down.
    uint64_t privacy_updates = 0;
    bool privacy_on_seen = false;
    bool privacy_off_seen = false;
    bool privacy_last_enabled = false;
    chast::PrivacyModeCode privacy_last_code = chast::PrivacyModeCode::Ok;
    std::string privacy_last_reason;
    double privacy_luma_before = -1.0;
    double privacy_luma_last = 0.0;
    uint64_t privacy_frames = 0;
    uint64_t privacy_frames_after_off = 0;
    double last_frame_luma = 0.0;
    bool privacy_probe = false;
    // SAS probe (verify --sas): the answers the host sent back, and whether
    // one of them reported the secure desktop as reached.
    bool sas_probe = false;
    uint64_t sas_updates = 0;
    bool sas_ok_seen = false;
    chast::SasCode sas_last_code = chast::SasCode::Ok;
    std::string sas_last_reason;
    // Stream preference probe (verify --stream-options): every answer, the
    // effective values of the last one, and the StreamInfo the host announced
    // after each applied quality/frame-rate change. The other encoder family
    // either arrived (then the original was restored) or was refused as
    // Unsupported with a reason.
    bool stream_options_probe = false;
    uint64_t stream_option_results = 0;
    chast::StreamOptionsCode stream_option_last_code = chast::StreamOptionsCode::Ok;
    chast::VideoCodec stream_option_last_codec = chast::VideoCodec::H264;
    uint16_t stream_option_last_fps = 0;
    chast::StreamQuality stream_option_last_quality = chast::StreamQuality::High;
    std::string stream_option_last_reason;
    chast::VideoCodec stream_option_base_codec = chast::VideoCodec::H264;
    uint16_t stream_option_change_fps = 0;
    chast::StreamQuality stream_option_change_quality = chast::StreamQuality::High;
    bool stream_option_change_update_seen = false;
    uint32_t stream_option_change_update_fps = 0;
    bool stream_option_restore_update_seen = false;
    uint32_t stream_option_restore_update_fps = 0;
    uint32_t stream_option_restore_update_bitrate = 0;
    // A quality-only step (Balanced with the frame-rate ceiling unchanged):
    // the StreamInfo it announced, whether the bitrate moved, and how many
    // keyframes it cost. oneVPL's H.264 tiers continue the coded sequence, so
    // that count stays zero; libavcodec's QSV encoder resets its MFX session
    // for the change and pays one, as does a reopened HEVC session.
    bool stream_option_rate_update_seen = false;
    uint32_t stream_option_rate_update_bitrate = 0;
    uint64_t stream_option_rate_keyframes = 0;
    std::string stream_option_rate_encoder;
    bool stream_option_alt_seen = false;
    bool stream_option_alt_ok = false;
    bool stream_option_alt_unsupported = false;
    chast::VideoCodec stream_option_alt_codec = chast::VideoCodec::H264;
    std::string stream_option_alt_reason;
    bool stream_option_codec_restored = false;
    std::vector<chast::DisplayDescription> displays;
    // HelloAck said the stream is the merged union of the outputs.
    bool hello_merged = false;
    // StreamInfo messages received, and the description from the last one.
    uint64_t stream_updates = 0;
    chast::ServerInfo last_update;
    // Mid-session display switches this receiver asked for (verify only): the
    // two requested indexes, the answers taken, and the last answer's detail.
    uint16_t switch_ok_index = chast::kDisplayAuto;
    uint16_t switch_bad_index = chast::kDisplayAuto;
    uint64_t display_switch_results = 0;
    uint64_t display_switch_ok = 0;
    uint64_t display_switch_refused = 0;
    uint16_t last_switch_index = 0;
    chast::DisplaySwitchCode last_switch_code = chast::DisplaySwitchCode::Ok;
    std::string last_switch_reason;
    // Display mode probe (verify --display-mode): the modes answer for the
    // streamed output, the requests the probe picked, and every answer.
    bool mode_probe = false;
    uint16_t mode_display = 0;
    uint64_t mode_lists = 0;
    uint64_t mode_results = 0;
    uint64_t mode_ok = 0;
    uint64_t mode_refused = 0;
    std::vector<chast::DisplayModeInfo> modes;
    chast::DisplayModeCode modes_code = chast::DisplayModeCode::Ok;
    std::string modes_error;
    bool mode_plan_ready = false;
    uint16_t mode_original_width = 0;
    uint16_t mode_original_height = 0;
    uint16_t mode_original_refresh = 0;
    uint16_t mode_target_width = 0;
    uint16_t mode_target_height = 0;
    uint16_t mode_target_refresh = 0;
    uint16_t mode_bad_width = 0;
    uint16_t mode_bad_height = 0;
    uint16_t mode_bad_refresh = 0;
    // What the StreamInfo after each real change described: the source size
    // the viewer must have seen, and whether it arrived at all.
    bool mode_change_update_seen = false;
    bool mode_restore_update_seen = false;
    bool mode_leave_update_seen = false;
    uint32_t mode_change_source_width = 0;
    uint32_t mode_change_source_height = 0;
    uint32_t mode_restore_source_width = 0;
    uint32_t mode_restore_source_height = 0;
    uint32_t mode_leave_source_width = 0;
    uint32_t mode_leave_source_height = 0;
    uint16_t last_mode_index = 0;
    uint16_t last_mode_width = 0;
    uint16_t last_mode_height = 0;
    uint16_t last_mode_refresh = 0;
    chast::DisplayModeCode last_mode_code = chast::DisplayModeCode::Ok;
    std::string last_mode_reason;
    // The refusal step's answer, kept apart from the last answer because the
    // probe goes on to leave the display changed.
    bool refused_mode_echoed = false;
    uint16_t refused_mode_index = 0;
    uint16_t refused_mode_width = 0;
    uint16_t refused_mode_height = 0;
    uint16_t refused_mode_refresh = 0;
    std::string refused_mode_reason;
    // Latency probes: the last clock-sync sample plus counters, and the frame
    // age (host capture -> local receipt) of the newest and worst frame seen.
    chast::LatencySample latency;
    uint64_t probes_sent = 0;
    uint64_t probe_errors = 0;
    uint64_t frames_without_capture = 0;
    double last_frame_age_ms = -1.0;
    double max_frame_age_ms = -1.0;
    // The largest key-frame access unit, in bytes, counted as frames arrive.
    // One IDR at the streamed geometry cannot cross a bottleneck faster than
    // its bits allow, so this size explains the observed peak beside the fixed
    // acceptance ceiling.
    uint64_t max_keyframe_bytes = 0;
    std::vector<IdrArrivalSample> idr_arrivals;
    // Bitrate and frame rate the last StreamInfo announced (the encoder's
    // target and ladder pick after ABR).
    uint32_t target_bitrate = 0;
    uint32_t framerate = 0;
    // Adaptive-bitrate recovery evidence: the lowest target announced and the
    // highest one announced after that low. The final announcement alone can
    // land on a legitimate backoff from a probe even though the controller
    // did recover when the link came back.
    uint32_t lowest_target_bitrate = 0;
    uint32_t recovered_target_bitrate = 0;
    // Pointer updates received, and how many of them carried a sprite. The
    // last state is reported so a verification run can show the pointer moved.
    uint64_t cursor_updates = 0;
    uint64_t cursor_shapes = 0;
    bool cursor_visible = false;
    int32_t cursor_x = 0;
    int32_t cursor_y = 0;
    // Fingerprint of the certificate the server presented.
    std::string peer_fingerprint;
    // --record: the access units the MP4 muxer wrote, and the reopened-file
    // check that proves players can parse what was recorded.
    bool recording = false;
    uint64_t record_samples = 0;
    uint64_t record_keyframes = 0;
    uint64_t record_skipped = 0;
    // Files the recording produced (base plus any rollover segments), and the
    // codec each was described with (a stream-options change can differ).
    std::vector<std::string> record_files;
    std::vector<chast::VideoCodec> record_codecs;
    bool record_ok = false;
    uint64_t record_verified_samples = 0;
    uint64_t record_verified_keyframes = 0;
    std::string record_error;
};

// The input script connect and verify replay. It exercises every action the
// protocol carries: an absolute move, a click, both wheel axes, a relative
// move, a chord that leaves a modifier down across other events, a two-finger
// touch gesture, a pen stroke with barrel and tilt, and a precision-trackpad
// pan and pinch.
std::vector<chast::InputEvent> input_script(int32_t origin_x, int32_t origin_y, bool keys) {
    std::vector<chast::InputEvent> events;
    auto mouse = [&](chast::MouseAction action, uint16_t buttons, int32_t x, int32_t y) {
        chast::InputEvent event;
        event.kind = chast::InputKind::Mouse;
        event.mouse.action = action;
        event.mouse.buttons = buttons;
        event.mouse.x = x;
        event.mouse.y = y;
        events.push_back(event);
    };
    auto key = [&](uint16_t usage, chast::KeyAction action, uint16_t modifiers) {
        chast::InputEvent event;
        event.kind = chast::InputKind::Key;
        event.key.hid_usage = usage;
        event.key.action = action;
        event.modifiers = modifiers;
        events.push_back(event);
    };
    auto touch = [&](chast::TouchAction action, uint8_t contact, int32_t x, int32_t y,
                     uint16_t pressure) {
        chast::InputEvent event;
        event.kind = chast::InputKind::Touch;
        event.touch.action = action;
        event.touch.contact = contact;
        event.touch.x = x;
        event.touch.y = y;
        event.touch.pressure = pressure;
        events.push_back(event);
    };
    auto pen = [&](chast::TouchAction action, int32_t x, int32_t y, uint16_t pressure,
                   uint8_t flags, int16_t tilt_x, int16_t tilt_y) {
        chast::InputEvent event;
        event.kind = chast::InputKind::Pen;
        event.pen.action = action;
        event.pen.x = x;
        event.pen.y = y;
        event.pen.pressure = pressure;
        event.pen.flags = flags;
        event.pen.tilt_x = tilt_x;
        event.pen.tilt_y = tilt_y;
        events.push_back(event);
    };
    auto gesture = [&](chast::GestureAction action, int32_t x, int32_t y) {
        chast::InputEvent event;
        event.kind = chast::InputKind::Gesture;
        event.gesture.action = action;
        event.gesture.x = x;
        event.gesture.y = y;
        events.push_back(event);
    };

    mouse(chast::MouseAction::Move, 0, origin_x + 10, origin_y + 10);
    mouse(chast::MouseAction::ButtonDown, chast::kMouseLeft, 0, 0);
    mouse(chast::MouseAction::ButtonUp, chast::kMouseLeft, 0, 0);
    mouse(chast::MouseAction::Wheel, 0, 0, -WHEEL_DELTA);
    mouse(chast::MouseAction::WheelHorizontal, 0, WHEEL_DELTA, 0);
    mouse(chast::MouseAction::MoveRelative, 0, 5, -3);
    if (keys) {
        key(0xE1, chast::KeyAction::Down, chast::kModifierLeftShift);  // Left Shift
        key(0x04, chast::KeyAction::Down, chast::kModifierLeftShift);  // A
        key(0x04, chast::KeyAction::Up, chast::kModifierLeftShift);
        key(0xE1, chast::KeyAction::Up, 0);
        touch(chast::TouchAction::Down, 0, origin_x + 20, origin_y + 20, 512);
        touch(chast::TouchAction::Down, 1, origin_x + 40, origin_y + 40, 512);
        touch(chast::TouchAction::Move, 1, origin_x + 45, origin_y + 45, 640);
        touch(chast::TouchAction::Up, 1, origin_x + 45, origin_y + 45, 0);
        touch(chast::TouchAction::Move, 0, origin_x + 25, origin_y + 25, 600);
        touch(chast::TouchAction::Up, 0, origin_x + 25, origin_y + 25, 0);
        pen(chast::TouchAction::Down, origin_x + 60, origin_y + 60, 300, 0, 10, -5);
        pen(chast::TouchAction::Move, origin_x + 70, origin_y + 65, 450,
            chast::kPenBarrel, 12, -6);
        pen(chast::TouchAction::Up, origin_x + 70, origin_y + 65, 0, 0, 0, 0);
        gesture(chast::GestureAction::Pan, -WHEEL_DELTA, WHEEL_DELTA);
        gesture(chast::GestureAction::Zoom, 0, WHEEL_DELTA);
    }
    return events;
}

// Gestures do not map one-to-one onto injections: a pan expands to one wheel
// step per moved axis, and a zoom wraps its wheel step in Ctrl down/up.
size_t injection_count(const std::vector<chast::InputEvent>& events) {
    size_t count = 0;
    for (const chast::InputEvent& event : events) {
        if (event.kind != chast::InputKind::Gesture) {
            ++count;
        } else if (event.gesture.action == chast::GestureAction::Zoom) {
            count += 3;
        } else {
            count += (event.gesture.x != 0 ? 1u : 0u) + (event.gesture.y != 0 ? 1u : 0u);
        }
    }
    return count;
}

bool same_event(const chast::InputEvent& a, const chast::InputEvent& b) {
    if (a.kind != b.kind || a.modifiers != b.modifiers) {
        return false;
    }
    switch (a.kind) {
        case chast::InputKind::Mouse:
            return a.mouse.action == b.mouse.action && a.mouse.buttons == b.mouse.buttons &&
                   a.mouse.x == b.mouse.x && a.mouse.y == b.mouse.y;
        case chast::InputKind::Key:
            return a.key.action == b.key.action && a.key.hid_usage == b.key.hid_usage;
        case chast::InputKind::Touch:
            return a.touch.action == b.touch.action && a.touch.contact == b.touch.contact &&
                   a.touch.x == b.touch.x && a.touch.y == b.touch.y &&
                   a.touch.pressure == b.touch.pressure;
        case chast::InputKind::Pen:
            return a.pen.action == b.pen.action && a.pen.x == b.pen.x && a.pen.y == b.pen.y &&
                   a.pen.pressure == b.pen.pressure && a.pen.flags == b.pen.flags &&
                   a.pen.tilt_x == b.pen.tilt_x && a.pen.tilt_y == b.pen.tilt_y;
        case chast::InputKind::Gesture:
            return a.gesture.action == b.gesture.action && a.gesture.x == b.gesture.x &&
                   a.gesture.y == b.gesture.y;
    }
    return false;
}

bool same_display(const chast::DisplayDescription& a, const chast::DisplayDescription& b) {
    return a.name == b.name && a.left == b.left && a.top == b.top && a.right == b.right &&
           a.bottom == b.bottom && a.rotation_degrees == b.rotation_degrees &&
           a.primary == b.primary;
}

// One host run over HostServer: the tool supplies the policy (display
// fallback, save sink, approval prompt, run length) and keeps its own stats
// view for the checks.
SenderStats run_sender(const Options& options, const std::string& save_path,
                       std::promise<ServerReady>* listening) {
    SenderStats stats;
    stats.save_path = save_path;
    bool ready_published = false;
    auto publish_ready = [&](bool value) {
        if (listening && !ready_published) {
            ready_published = true;
            ServerReady ready;
            ready.ok = value;
            ready.fingerprint = value ? stats.fingerprint : std::string();
            listening->set_value(std::move(ready));
        }
    };
    auto fail = [&](std::string message) {
        stats.error = std::move(message);
        stats.ok = false;
        publish_ready(false);
        return stats;
    };

    struct FileCloser {
        void operator()(FILE* file) const {
            if (file) {
                std::fclose(file);
            }
        }
    };
    std::unique_ptr<FILE, FileCloser> sink;
    if (!save_path.empty()) {
        FILE* raw = nullptr;
        if (fopen_s(&raw, save_path.c_str(), "wb") != 0 || !raw) {
            return fail("could not open " + save_path);
        }
        sink.reset(raw);
    }

    chast::HostServerConfig config;
    config.settings.bind_address = options.bind;
    config.settings.port = options.port;
    config.settings.allow_input = options.input;
    config.settings.allow_clipboard = options.clipboard;
    config.settings.allow_audio = options.audio;
    config.audio_silence_gate_ms = options.audio_silence_gate_ms;
    config.settings.allow_microphone = options.microphone;
    config.settings.allow_privacy_mode = options.privacy;
    if (options.sas) {
        // The real secure desktop is never involved: the loopback only proves
        // the request reaches the host and the answer reaches the viewer.
        config.send_sas = [](std::string*) { return true; };
    }
    if (options.synthetic_audio) {
        config.audio_capture = [](std::string* capture_error) {
            return make_synthetic_capture(capture_error);
        };
    }
    if (options.microphone && options.microphone_recorder) {
        std::shared_ptr<MicrophoneRecorder> recorder = options.microphone_recorder;
        config.microphone_player =
            [recorder](const chast::AudioPlayerConfig& player, std::string*)
            -> std::unique_ptr<chast::IAudioPlayer> {
            return std::make_unique<RecordingMicrophonePlayer>(recorder, player.render_sink);
        };
    }
    config.settings.token_mode = options.token_reuse ? chast::HostTokenMode::Reusable
                                                     : chast::HostTokenMode::OneTime;
    config.settings.access_token = options.token;
    if (!options.password.empty()) {
        config.settings.password_hash = chast::hash_password(options.password);
    }
    config.settings.totp_secret = options.totp_secret;
    // This tool is CLI/automation, so the access token is its credential. With
    // --approve an operator is present and the click flow replaces it.
    if (options.auth_mode_set) {
        config.settings.auth_mode = options.auth_mode;
        config.settings.require_approval =
            options.auth_mode != chast::HostAuthMode::Password;
        config.settings.token_auth = !options.approve;
    } else if (options.approve) {
        config.settings.auth_mode = chast::HostAuthMode::Click;
        config.settings.require_approval = true;
        config.settings.token_auth = false;
    } else if (!options.password.empty()) {
        config.settings.auth_mode = chast::HostAuthMode::Password;
        config.settings.require_approval = false;
        config.settings.token_auth = true;
    } else {
        config.settings.token_auth = true;
    }
    config.settings.codec = options.codec;
    config.settings.bitrate_kbps = options.bitrate_kbps;
    config.settings.framerate = static_cast<uint16_t>(options.framerate);
    config.settings.quality = options.quality;
    // This probe asserts exact manual rates and keyframe cost. Network-driven
    // QoS has separate trace and multi-viewer tests and must not move those
    // rates while the probe is measuring a codec change. The plain loopback
    // makes the same promise, so it opts out too; --netem is the probe whose
    // purpose is to drive the adaptive controller. adaptive_bitrate keeps its
    // RustDesk meaning (ratio only), so exact rates also pin the FPS.
    if (options.stream_options || (options.mode == "verify" && !options.netem)) {
        config.adaptive_bitrate = false;
        config.adaptive_fps = false;
    }
    if (options.display_set) {
        config.settings.display = static_cast<uint16_t>(options.display);
    }
    config.dry_run_input =
        options.input_dry_run || (options.input && options.mode == "verify" && !options.input_real);
    config.want_hdr = options.config.want_hdr;
    config.capture_cursor = options.config.capture_cursor;
    config.encoder_backend = options.encoder;
    config.serve_once = true;
    config.run_seconds = options.seconds;
    config.reannounce = options.reannounce;
    config.keyframe_interval_ms = options.keyframe_ms;
    config.resolution_probe_percent = static_cast<uint16_t>(options.resolution);
    config.first_client_timeout_ms = static_cast<uint32_t>(options.wait_seconds * 1000.0);
    config.media_timing_trace = options.audio_playout_trace;
    if (!options.quiet || config.media_timing_trace) {
        const auto log_start = std::chrono::steady_clock::now();
        config.log = [log_start, quiet = options.quiet](const std::string& message) {
            if (quiet && message.rfind("media-link:", 0) != 0) return;
            const double elapsed =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - log_start)
                    .count();
            std::printf("quic: [%7.2f] %s\n", elapsed, message.c_str());
        };
    }
    if (options.approve) {
        // Runs on the host thread while wait_for_client() is blocked, so
        // reading stdin here cannot stall the transport's own workers.
        config.approve_client = [](const chast::ClientRequest& request) {
            const std::string display =
                request.display == chast::kDisplayAuto ? "auto"
                                                       : std::to_string(request.display);
            std::printf("quic: %s asks to connect (display %s); allow? [y/N] ",
                        request.peer_address.empty() ? "a client" : request.peer_address.c_str(),
                        display.c_str());
            std::fflush(stdout);
            char line[16]{};
            if (!std::fgets(line, sizeof(line), stdin)) {
                std::printf("\n");
                return chast::ClientApproval{};
            }
            return chast::ClientApproval{line[0] == 'y' || line[0] == 'Y',
                                         request.permissions};
        };
    }
    if (sink) {
        config.packet = [&sink](const chast::FrameHeader&, const uint8_t* data, size_t size) {
            std::fwrite(data, 1, size, sink.get());
        };
    }
    config.input_event = [&stats, &options](const chast::InputEvent& event) {
        stats.input_events.push_back(event);
        if (!options.dump_input) {
            return;
        }
        if (event.kind == chast::InputKind::Mouse) {
            std::printf("input: mouse action=%u buttons=%u x=%d y=%d state=0x%03X\n",
                        static_cast<unsigned>(event.mouse.action), event.mouse.buttons,
                        event.mouse.x, event.mouse.y, event.modifiers);
        } else if (event.kind == chast::InputKind::Key) {
            std::printf("input: key action=%u usage=0x%02X state=0x%03X\n",
                        static_cast<unsigned>(event.key.action), event.key.hid_usage,
                        event.modifiers);
        } else if (event.kind == chast::InputKind::Touch) {
            std::printf("input: touch action=%u contact=%u x=%d y=%d pressure=%u state=0x%03X\n",
                        static_cast<unsigned>(event.touch.action),
                        static_cast<unsigned>(event.touch.contact), event.touch.x, event.touch.y,
                        static_cast<unsigned>(event.touch.pressure), event.modifiers);
        } else if (event.kind == chast::InputKind::Gesture) {
            std::printf("input: gesture action=%u x=%d y=%d state=0x%03X\n",
                        static_cast<unsigned>(event.gesture.action), event.gesture.x,
                        event.gesture.y, event.modifiers);
        } else {
            std::printf("input: pen action=%u x=%d y=%d pressure=%u flags=0x%02X tilt=%d,%d "
                        "state=0x%03X\n",
                        static_cast<unsigned>(event.pen.action), event.pen.x, event.pen.y,
                        static_cast<unsigned>(event.pen.pressure),
                        static_cast<unsigned>(event.pen.flags), event.pen.tilt_x,
                        event.pen.tilt_y, event.modifiers);
        }
    };
    if (options.fake_clipboard) {
        std::shared_ptr<FakeClipboard> clipboard = options.fake_clipboard;
        config.clipboard_read = [clipboard](chast::ClipboardContent& content) {
            return clipboard->read(content);
        };
        config.clipboard_write = [clipboard](const chast::ClipboardContent& content) {
            return clipboard->write(content);
        };
    }
    config.settings.allow_file_transfer =
        options.file_upload || options.file_download || options.file_browse;
    config.settings.file_receive_directory = options.file_receive_dir;
    // verify passes --port-forward, which enlists the in-process host too.
    config.settings.allow_port_forward =
        options.allow_port_forward || options.port_forward || options.port_forward_local;
    // verify passes --terminal, which enlists the in-process host too.
    config.settings.allow_terminal = options.allow_terminal || options.terminal;
    // verify passes --camera, which enlists the in-process host too.
    config.settings.allow_camera = options.allow_camera || options.camera;
    config.settings.audit_spool = options.audit_spool;
    config.file_received = [&stats](const std::string& path, uint64_t bytes) {
        ++stats.files_received;
        stats.file_bytes_received += bytes;
        stats.received_file_paths.push_back(path);
    };
    if (options.chat_probe) {
        std::shared_ptr<ChatProbe> chat = options.chat_probe;
        config.chat_message = [chat](const std::string& text) {
            std::lock_guard<std::mutex> lock(chat->mutex);
            chat->host_received.push_back(text);
        };
        config.text_input = [chat](const std::string& text) {
            std::lock_guard<std::mutex> lock(chat->mutex);
            chat->host_texts.push_back(text);
        };
    }

    std::string error;
    std::unique_ptr<chast::HostServer> server;
    if (options.file_download || options.chat_probe) {
        // Both probes start from the announcement: the stream is live, so a
        // queued line is accepted and the offered file has a viewer to take it.
        std::shared_ptr<ChatProbe> chat = options.chat_probe;
        const bool download = options.file_download;
        config.stream_announced = [&server, &stats, source = options.download_source,
                                   chat, download](const chast::ServerInfo&) {
            if (chat && !stats.chat_greeting_queued) {
                stats.chat_greeting_queued = true;
                if (!server->send_chat(kHostChatLine)) {
                    stats.error = "send_chat: the host refused the greeting";
                }
            }
            if (!download || stats.download_queued) {
                return;
            }
            stats.download_queued = true;
            std::string start_error;
            if (!server->start_file_download(source, &start_error)) {
                stats.error = "start_file_download: " + start_error;
                std::fprintf(stderr, "start_file_download: %s\n", start_error.c_str());
            }
        };
    }
    server = chast::HostServer::create(std::move(config), &error);
    if (!server) {
        return fail("QUIC server: " + error);
    }
    const chast::HostStatus initial = server->status();
    stats.fingerprint = initial.fingerprint;
    publish_ready(true);
    if (!options.quiet) {
        std::printf("quic: identity SHA256 %s\n",
                    chast::format_fingerprint(stats.fingerprint).c_str());
        if (!initial.token.empty()) {
            std::printf("quic: access token %s (%s)\n", initial.token.c_str(),
                        options.token_reuse ? "reusable" : "one-time");
        }
        if (options.approve) {
            std::printf("quic: every viewer will need operator approval\n");
        }
    }

    server->start();
    server->wait();
    const chast::HostStatus status = server->status();

    stats.client_connected = status.stats.client_connected;
    stats.requested_display = status.requested_display;
    stats.display_index = status.display_index;
    stats.display_merged = status.display_merged;
    stats.codec = status.stream.codec;
    stats.chroma = status.stream.chroma;
    stats.width = status.stream.width;
    stats.height = status.stream.height;
    stats.source_width = status.stream.source_width;
    stats.source_height = status.stream.source_height;
    stats.resolution_percent = status.stats.resolution_percent;
    stats.resolution_changes = status.stats.resolution_changes;
    stats.origin_x = status.stream.origin_x;
    stats.origin_y = status.stream.origin_y;
    stats.encoder = status.stream.encoder;
    stats.displays = status.stream.displays;
    stats.input_enabled = options.input;
    stats.input_stats = status.stats.input_stats;
    stats.input_releases = status.stats.input_releases;
    stats.clipboard_enabled = options.clipboard;
    stats.clipboard_sent = status.stats.clipboard_sent;
    stats.clipboard_received = status.stats.clipboard_received;
    stats.audio_info = status.stream.audio;
    stats.audio_announced = status.stream.audio.enabled;
    stats.audio_active = status.stats.audio_active;
    stats.audio_packets = status.stats.audio_packets;
    stats.audio_bytes = status.stats.audio_bytes;
    stats.audio_dropped = status.stats.audio_dropped;
    stats.audio_capture_dropped = status.stats.audio_capture_dropped;
    stats.audio_send_dropped = status.stats.audio_send_dropped;
    stats.audio_stale_dropped = status.stats.audio_stale_dropped;
    stats.audio_max_submit_gap_ms = status.stats.audio_max_submit_gap_ms;
    stats.audio_max_capture_age_ms = status.stats.audio_max_capture_age_ms;
    stats.audio_datagrams_framed = status.stats.audio_datagrams_framed;
    stats.audio_datagram_submit_to_framed_us =
        status.stats.audio_datagram_submit_to_framed_us;
    stats.audio_datagram_max_submit_to_framed_us =
        status.stats.audio_datagram_max_submit_to_framed_us;
    stats.audio_datagram_submit_to_framed_over_100ms =
        status.stats.audio_datagram_submit_to_framed_over_100ms;
    stats.audio_datagrams_pending = status.stats.audio_datagrams_pending;
    stats.audio_errors = status.stats.audio_errors;
    stats.audio_capture_recoveries = status.stats.audio_capture_recoveries;
    stats.audio_gate_transitions = status.stats.audio_gate_transitions;
    stats.audio_recovering = status.stats.audio_recovering;
    stats.microphone_enabled = status.stream.microphone_enabled;
    stats.microphone_active = status.stats.microphone_active;
    stats.microphone_streams = status.stats.microphone_streams;
    stats.microphone_packets = status.stats.microphone_packets;
    stats.microphone_bytes = status.stats.microphone_bytes;
    stats.microphone_frames = status.stats.microphone_frames;
    stats.microphone_errors = status.stats.microphone_errors;
    stats.microphone_underruns = status.stats.microphone_underruns;
    stats.privacy_mode_changes = status.stats.privacy_mode_changes;
    stats.privacy_mode_active = status.stats.privacy_mode_active;
    stats.sas_requests = status.stats.sas_requests;
    stats.sas_failures = status.stats.sas_failures;
    stats.chat_sent = status.stats.chat_sent;
    stats.chat_received = status.stats.chat_received;
    stats.text_received = status.stats.text_received;
    stats.stream_option_requests = status.stats.stream_option_requests;
    stats.stream_option_changes = status.stats.stream_option_changes;
    stats.stream_option_failures = status.stats.stream_option_failures;
    if (options.microphone_recorder) {
        stats.microphone_recording = options.microphone_recorder->result();
    }
    stats.stats_received = status.stats.stats_received;
    stats.peer = status.stats.peer;
    stats.peer_left = status.stats.peer_left;
    stats.stream_updates_sent = status.stats.stream_updates;
    stats.display_switches = status.stats.display_switches;
    stats.display_switch_failures = status.stats.display_switch_failures;
    stats.display_mode_changes = status.stats.display_mode_changes;
    stats.display_mode_failures = status.stats.display_mode_failures;
    stats.frames = status.stats.frames;
    stats.encoded = status.stats.encoded;
    stats.keyframes = status.stats.keyframes;
    stats.bytes = status.stats.bytes;
    stats.pointer_only = status.stats.pointer_only;
    stats.repeats = status.stats.repeats;
    stats.cursor_sent = status.stats.cursor_sent;
    stats.send_errors = status.stats.send_errors;
    stats.target_bitrate = status.stats.target_bitrate;
    stats.abr_lowest_target = status.stats.lowest_target_bitrate;
    stats.framerate = status.stats.framerate;
    stats.abr_changes = status.stats.abr_changes;
    stats.video_receipts = status.stats.video_receipts;
    stats.video_delivery_ms = status.stats.video_delivery_ms;
    stats.video_pending_ms = status.stats.video_pending_ms;
    stats.video_idr_send = status.stats.video_idr_send;
    stats.rtt_ms = status.stats.rtt_ms;
    stats.send_kbps = status.stats.send_kbps;
    stats.files_sent = status.stats.files_sent;
    stats.file_bytes_sent = status.stats.file_bytes_sent;
    stats.file_send_failures = status.stats.file_send_failures;
    stats.error = status.error;

    if (!options.quiet || !stats.error.empty()) {
        std::printf("sender: frames=%llu encoded=%llu keyframes=%llu pointer-only=%llu "
                    "repeats=%llu bytes=%llu send-errors=%llu stream-updates=%llu\n",
                    static_cast<unsigned long long>(stats.frames),
                    static_cast<unsigned long long>(stats.encoded),
                    static_cast<unsigned long long>(stats.keyframes),
                    static_cast<unsigned long long>(stats.pointer_only),
                    static_cast<unsigned long long>(stats.repeats),
                    static_cast<unsigned long long>(stats.bytes),
                    static_cast<unsigned long long>(stats.send_errors),
                    static_cast<unsigned long long>(stats.stream_updates_sent));
        std::printf("sender: cursor sent=%llu shapes=%llu bytes=%llu dropped=%llu errors=%llu\n",
                    static_cast<unsigned long long>(stats.cursor_sent),
                    static_cast<unsigned long long>(status.stats.cursor_shapes),
                    static_cast<unsigned long long>(status.stats.cursor_bytes),
                    static_cast<unsigned long long>(status.stats.cursor_dropped),
                    static_cast<unsigned long long>(status.stats.cursor_errors));
        std::printf("sender: target-bitrate=%u kbps lowest=%u kbps framerate=%u "
                    "abr-changes=%llu rtt=%.1f ms send-rate=%.1f kbps\n",
                    stats.target_bitrate / 1000u, stats.abr_lowest_target / 1000u,
                    stats.framerate, static_cast<unsigned long long>(stats.abr_changes),
                    stats.rtt_ms, stats.send_kbps);
        std::printf("sender: picture=%ux%u source=%ux%u resolution=%u%% changes=%llu\n",
                    stats.width, stats.height, stats.source_width, stats.source_height,
                    stats.resolution_percent,
                    static_cast<unsigned long long>(stats.resolution_changes));
        if (stats.stats_received) {
            std::printf("sender: peer received=%llu decoded=%llu digest=%016llX\n",
                        static_cast<unsigned long long>(stats.peer.received),
                        static_cast<unsigned long long>(stats.peer.decoded),
                        static_cast<unsigned long long>(stats.peer.digest));
        }
        if (options.input) {
            std::printf("sender: input received=%llu applied=%llu rejected=%llu "
                        "failed=%llu dropped=%llu releases=%llu\n",
                        static_cast<unsigned long long>(stats.input_events.size()),
                        static_cast<unsigned long long>(stats.input_stats.applied),
                        static_cast<unsigned long long>(stats.input_stats.rejected),
                        static_cast<unsigned long long>(stats.input_stats.failed),
                        static_cast<unsigned long long>(stats.input_stats.dropped),
                        static_cast<unsigned long long>(stats.input_releases));
        }
        if (options.clipboard) {
            std::printf("sender: clipboard sent=%llu received=%llu\n",
                        static_cast<unsigned long long>(stats.clipboard_sent),
                        static_cast<unsigned long long>(stats.clipboard_received));
        }
        if (options.audio) {
            std::printf("sender: audio announced=%d active=%d %s %u Hz %u ch %u kbps "
                        "packets=%llu bytes=%llu dropped=%llu capture-drops=%llu "
                        "send-drops=%llu stale=%llu errors=%llu "
                        "recoveries=%llu gates=%llu recovering=%d\n",
                        stats.audio_announced ? 1 : 0, stats.audio_active ? 1 : 0,
                        audio_codec_name(stats.audio_info.codec),
                        stats.audio_info.sample_rate, stats.audio_info.channels,
                        stats.audio_info.bitrate / 1000u,
                        static_cast<unsigned long long>(stats.audio_packets),
                        static_cast<unsigned long long>(stats.audio_bytes),
                        static_cast<unsigned long long>(stats.audio_dropped),
                        static_cast<unsigned long long>(stats.audio_capture_dropped),
                        static_cast<unsigned long long>(stats.audio_send_dropped),
                        static_cast<unsigned long long>(stats.audio_stale_dropped),
                        static_cast<unsigned long long>(stats.audio_errors),
                        static_cast<unsigned long long>(stats.audio_capture_recoveries),
                        static_cast<unsigned long long>(stats.audio_gate_transitions),
                        stats.audio_recovering ? 1 : 0);
        }
        if (options.microphone) {
            std::printf("sender: microphone announced=%d active=%d streams=%llu "
                        "packets=%llu bytes=%llu frames=%llu errors=%llu underruns=%llu "
                        "recorded=%llu samples rms=%.0f tone=%.0f Hz\n",
                        stats.microphone_enabled ? 1 : 0, stats.microphone_active ? 1 : 0,
                        static_cast<unsigned long long>(stats.microphone_streams),
                        static_cast<unsigned long long>(stats.microphone_packets),
                        static_cast<unsigned long long>(stats.microphone_bytes),
                        static_cast<unsigned long long>(stats.microphone_frames),
                        static_cast<unsigned long long>(stats.microphone_errors),
                        static_cast<unsigned long long>(stats.microphone_underruns),
                        static_cast<unsigned long long>(stats.microphone_recording.samples),
                        stats.microphone_recording.rms,
                        stats.microphone_recording.frequency_hz);
        }
    }
    stats.ok = stats.error.empty();
    return stats;
}

ReceiverStats run_receiver(const Options& options, std::shared_future<ServerReady> server_ready) {
    ReceiverStats stats;
    // The worker remains scoped below the objects it uses, so exception
    // unwinding joins it before destroying them. Early returns must also join
    // before fail() copies stats, not merely when the worker is destroyed.
    std::jthread* audio_worker = nullptr;
    auto fail = [&](std::string message) {
        if (audio_worker && audio_worker->joinable()) {
            audio_worker->request_stop();
            audio_worker->join();
        }
        stats.error = std::move(message);
        stats.ok = false;
        return stats;
    };

    ServerReady ready;
    if (server_ready.valid()) {
        if (server_ready.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
            return fail("the local server did not start");
        }
        ready = server_ready.get();
        if (!ready.ok) {
            return fail("the local server did not start");
        }
    }

    std::string pinned = chast::normalize_fingerprint(options.fingerprint);
    if (!options.fingerprint.empty() && pinned.empty()) {
        return fail("--fingerprint is not a SHA-256 fingerprint");
    }
    if (pinned.empty()) {
        // verify starts the server itself, so it can take the identity from
        // there instead of asking the caller to copy it.
        pinned = ready.fingerprint;
    }
    if (pinned.empty() && !options.insecure) {
        return fail("no pinned server identity: pass --fingerprint <SHA256> "
                    "(printed by serve), or --insecure for local development");
    }

    // The carrier is transport only: it exposes the remote QUIC endpoint as a
    // loopback UDP socket, so pinning, tokens and every protocol message stay
    // end to end between the same endpoints as a direct session.
    std::unique_ptr<chast::CarrierBridge> carrier_bridge;
    if (options.transport != "udp") {
        std::string carrier_host;
        uint16_t carrier_port = 0;
        if (!options.carrier.empty()) {
            if (!parse_host_port(options.carrier, carrier_host, carrier_port)) {
                return fail("--carrier wants host:port");
            }
        } else {
            if (options.port == 0 || options.port == 65535) {
                return fail("--transport " + options.transport +
                            " needs --carrier <host:port> when the QUIC port is " +
                            std::to_string(static_cast<unsigned>(options.port)));
            }
            carrier_host = options.host;
            carrier_port = static_cast<uint16_t>(options.port + 1);
        }
        chast::CarrierBridgeConfig carrier_config;
        carrier_config.host = carrier_host;
        carrier_config.port = carrier_port;
        carrier_config.transport = options.transport == "ws"
                                       ? chast::CarrierTransport::kWebSocket
                                       : chast::CarrierTransport::kTcp;
        carrier_config.host_id = options.carrier_host_id;
        carrier_config.token = options.carrier_token;
        std::string carrier_error;
        carrier_bridge = chast::CarrierBridge::open(carrier_config, &carrier_error);
        if (!carrier_bridge) {
            return fail(options.transport + " carrier " + carrier_host + ":" +
                        std::to_string(static_cast<unsigned>(carrier_port)) + ": " +
                        carrier_error);
        }
        stats.transport = chast::carrier_transport_name(carrier_bridge->transport());
        if (!options.quiet) {
            const std::string shared_note = options.carrier_host_id.empty()
                                                ? std::string()
                                                : " for host " + options.carrier_host_id;
            std::printf("carrier: %s to %s:%u%s, feeding the QUIC client on 127.0.0.1:%u\n",
                        stats.transport.c_str(), carrier_host.c_str(),
                        static_cast<unsigned>(carrier_port), shared_note.c_str(),
                        static_cast<unsigned>(carrier_bridge->local_port()));
        }
    }

    chast::QuicClientConfig client_config;
    client_config.host = carrier_bridge ? "127.0.0.1" : options.host;
    client_config.port = carrier_bridge ? carrier_bridge->local_port() : options.port;
    client_config.pinned_fingerprint = pinned;
    client_config.allow_any_certificate = pinned.empty() && options.insecure;
    client_config.access_token = options.token;
    client_config.password = options.password;
    client_config.totp = options.totp;
    client_config.access_ticket = options.access_ticket_bytes;
    client_config.access_ticket_key = options.access_ticket_key;
    client_config.audit_ref = options.audit_ref;
    client_config.audio_datagram = !options.audio_stream;
    client_config.codec_preference = options.codec == chast::VideoCodec::Hevc ? chast::StreamCodecPreference::Hevc :
        options.codec == chast::VideoCodec::Av1 ? chast::StreamCodecPreference::Av1 :
        options.codec == chast::VideoCodec::Vp9 ? chast::StreamCodecPreference::Vp9 :
        chast::StreamCodecPreference::H264;
    // The tool decoder is libvpx, which handles both VP9 profiles; advertise
    // that capability and let --chroma decide only what this session votes for.
    client_config.decoding_444 = chast::kVideoCodecVp9;
    client_config.prefer_chroma = options.chroma;
    if (client_config.totp.empty() && !options.totp_secret.empty()) {
        // Computed right before the Hello so the 30 s window is fresh.
        std::vector<uint8_t> key;
        if (!chast::parse_totp_secret(options.totp_secret, key)) {
            return fail("--totp-secret is not base32");
        }
        char code[8]{};
        std::snprintf(code, sizeof(code), "%06u",
                      chast::totp_code(key, static_cast<uint64_t>(std::time(nullptr))));
        client_config.totp = code;
    }
    std::string error;
    std::unique_ptr<chast::QuicSession> session =
        chast::QuicSession::create_client(client_config, &error);
    if (!session) {
        return fail("QUIC client: " + error);
    }
    chast::Error connected = session->connect(std::chrono::seconds(30));
    if (!connected.ok()) {
        return fail("connect: " + connected.to_string());
    }
    stats.peer_fingerprint = session->peer_fingerprint();
    if (!options.quiet) {
        std::printf("quic: server identity SHA256 %s%s\n",
                    chast::format_fingerprint(stats.peer_fingerprint).c_str(),
                    pinned.empty() ? " (unverified)" : " (pinned)");
    }

    chast::ServerInfo info;
    const uint16_t requested_display =
        options.display_set ? static_cast<uint16_t>(options.display) : chast::kDisplayAuto;
    chast::Error handshaken =
        session->handshake(info, std::chrono::seconds(15), requested_display);
    if (!handshaken.ok()) {
        return fail("handshake: " + handshaken.to_string());
    }
    stats.codec = info.codec;
    stats.chroma = info.chroma;
    stats.width = info.width;
    stats.height = info.height;
    stats.source_width = info.source_width;
    stats.source_height = info.source_height;
    stats.hello_width = info.width;
    stats.hello_height = info.height;
    stats.origin_x = info.origin_x;
    stats.origin_y = info.origin_y;
    stats.input_enabled = info.input_enabled;
    stats.clipboard_enabled = info.clipboard_enabled;
    stats.displays = info.displays;
    stats.hello_merged = info.merged;
    stats.target_bitrate = info.bitrate;
    stats.framerate = info.framerate;
    stats.audio_info = info.audio;
    stats.audio_announced = info.audio.enabled;
    stats.audio_datagram = info.audio_datagram;
    stats.microphone_announced = info.microphone_enabled;
    if (!options.quiet) {
        std::printf("quic: connected, server streams %s%s %ux%u from %ux%u at %u kbps (%s)\n",
                    chast_tools::codec_name(info.codec),
                    info.chroma == chast::VideoChroma::Yuv444 ? " 4:4:4" : " 4:2:0",
                    info.width, info.height,
                    info.source_width, info.source_height, info.bitrate / 1000u,
                    info.encoder.c_str());
        if (!options.token.empty()) {
            std::printf("quic: access token accepted\n");
        }
        std::printf("quic: server has %zu display%s\n", info.displays.size(),
                    info.displays.size() == 1 ? "" : "s");
        for (size_t i = 0; i < info.displays.size(); ++i) {
            const chast::DisplayDescription& display = info.displays[i];
            std::printf("quic:   [%zu] %s %dx%d at %d,%d rotation %u%s\n", i,
                        display.name.empty() ? "(unnamed)" : display.name.c_str(),
                        display.right - display.left, display.bottom - display.top,
                        display.left, display.top,
                        static_cast<unsigned>(display.rotation_degrees),
                        display.primary ? " primary" : "");
        }
        if (info.merged) {
            std::printf("quic: the stream is the merged layout of %zu display%s\n",
                        info.displays.size(), info.displays.size() == 1 ? "" : "s");
        }
        if (options.display_set && options.display == chast::kDisplayAll) {
            std::printf("quic: asked the server for the merged layout\n");
        } else if (options.display_set) {
            std::printf("quic: asked the server for display %zu\n", options.display);
        } else {
            std::printf("quic: let the server choose the display\n");
        }
        if (options.input) {
            std::printf("quic: server input %s (origin %d,%d)\n",
                        info.input_enabled ? "enabled" : "disabled", info.origin_x,
                        info.origin_y);
        }
        if (options.clipboard) {
            std::printf("quic: server clipboard %s\n",
                        info.clipboard_enabled ? "enabled" : "disabled");
        }
        if (options.audio) {
            std::printf("quic: server audio %s (%s %u Hz %u ch %u kbps)\n",
                        info.audio.enabled ? "enabled" : "disabled",
                        audio_codec_name(info.audio.codec), info.audio.sample_rate,
                        info.audio.channels, info.audio.bitrate / 1000u);
        }
        if (options.microphone) {
            std::printf("quic: server microphone %s\n",
                        info.microphone_enabled ? "granted" : "not granted");
        }
    }
    if (options.input) {
        if (!info.input_enabled) {
            return fail("the server refused input (it was not started with --input)");
        }
        // Sent before the frame loop: the server injects on its own thread, so
        // these land while the stream is already running and the check does
        // not depend on frame timing.
        stats.input_sent = input_script(info.origin_x, info.origin_y, !options.input_real);
        for (const chast::InputEvent& event : stats.input_sent) {
            if (chast::Error sent = session->send_input(event); !sent.ok()) {
                ++stats.input_errors;
                if (stats.input_errors == 1) {
                    std::fprintf(stderr, "send_input: %s\n", sent.to_string().c_str());
                }
            }
        }
        // The viewer does this whenever it gives up control; here it also
        // proves the release message travels and reaches the injector.
        if (chast::Error released = session->release_input(); !released.ok()) {
            ++stats.input_errors;
            std::fprintf(stderr, "release_input: %s\n", released.to_string().c_str());
        }
    }

    if (options.clipboard) {
        if (!info.clipboard_enabled) {
            return fail("the server refused clipboard (it was not started with --clipboard)");
        }
        if (options.mode == "verify") {
            // The fake backend proves the exact five-format item, so verify
            // uploads a fixed one; connect may still upload a text given on
            // the command line through the legacy message.
            chast::ClipboardContent content =
                rich_clipboard_probe("chast clipboard: viewer upload \xE2\x9C\x93");
            if (chast::Error sent = session->send_clipboard_content(std::move(content));
                !sent.ok()) {
                ++stats.clipboard_errors;
                if (stats.clipboard_errors == 1) {
                    std::fprintf(stderr, "send_clipboard_content: %s\n",
                                 sent.to_string().c_str());
                }
            } else {
                ++stats.clipboard_sent;
            }
            // Declare more than the protocol allows without carrying the
            // bytes: the receiver must reject it from the header, drop this
            // stream, keep the item above and stay connected.
            std::vector<uint8_t> over_limit = chast::encode_clipboard_stream(
                rich_clipboard_probe("chast clipboard: over-limit"));
            if (over_limit.size() < chast::kClipboardStreamHeaderSize) {
                return fail("could not encode the over-limit clipboard probe");
            }
            const uint64_t declared =
                static_cast<uint64_t>(chast::kMaxClipboardTotalBytes) + 1;
            for (int i = 0; i < 8; ++i) {
                over_limit[16 + i] = static_cast<uint8_t>(declared >> (8 * i));
            }
            if (chast::Error sent = session->send_clipboard_blob(std::move(over_limit));
                !sent.ok()) {
                ++stats.clipboard_errors;
                std::fprintf(stderr, "send_clipboard_blob: %s\n",
                             sent.to_string().c_str());
            } else {
                stats.clipboard_over_limit_sent = true;
            }
        } else if (!options.send_clipboard.empty()) {
            if (chast::Error sent = session->send_clipboard(1, options.send_clipboard);
                !sent.ok()) {
                ++stats.clipboard_errors;
                std::fprintf(stderr, "send_clipboard: %s\n", sent.to_string().c_str());
            } else {
                ++stats.clipboard_sent;
            }
        }
    }

    // Give the rejected blob time to arrive first, so its handling is what
    // the follow-up send proves survived.
    const auto clipboard_followup_at =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(250);

    // ---- file upload probe (verify --file-upload) ----
    // Five offers in sequence: a complete file, a truncated first attempt that
    // leaves a resumable prefix, the rest of that file resumed at the prefix,
    // a file below a relative directory, and one whose advertised digest
    // cannot match. The host checks the digest before it renames a file into
    // place, so the bytes on disk close the loop.
    const uint32_t kFileProbeId = 0x0F11E001u;
    stats.file_probe = options.file_upload;
    struct FileProbeStage {
        chast::FileOffer offer;
        std::vector<uint8_t> content;
        size_t send_from = 0;
        size_t send_to = 0;
        uint64_t answer_offset = 0;
        chast::FileCode answer = chast::FileCode::Ok;
        chast::FileCode result = chast::FileCode::Ok;
        uint64_t result_received = 0;
        bool expect_result = true;
        const char* label = "";
    };
    std::vector<FileProbeStage> file_stages;
    size_t file_stage_index = 0;
    enum class FileStep { Offer, WaitAnswer, SendData, WaitResult, Done };
    FileStep file_step = FileStep::Offer;
    size_t file_position = 0;
    if (stats.file_probe) {
        if (!info.file_transfer_enabled) {
            return fail("the server did not announce file transfer");
        }
        const std::vector<uint8_t> payload = file_probe_content(kFileProbeBytes);
        std::array<uint8_t, 32> digest{};
        if (!chast::sha256(payload.data(), payload.size(), digest)) {
            return fail("could not hash the file probe payload");
        }
        auto add_stage = [&](const char* label, const std::string& name, size_t send_from,
                             size_t send_to, bool resume, chast::FileCode result,
                             uint64_t result_received, uint64_t answer_offset) {
            FileProbeStage stage;
            stage.label = label;
            stage.offer.transfer_id =
                kFileProbeId + static_cast<uint32_t>(file_stages.size());
            stage.offer.name = name;
            stage.offer.size = payload.size();
            stage.offer.sha256 = digest;
            stage.offer.resume = resume;
            stage.content = payload;
            stage.send_from = send_from;
            stage.send_to = send_to;
            stage.result = result;
            stage.result_received = result_received;
            stage.answer_offset = answer_offset;
            file_stages.push_back(std::move(stage));
        };
        add_stage("fresh", "chast-verify-upload.bin", 0, payload.size(), false,
                  chast::FileCode::Ok, payload.size(), 0);
        add_stage("truncated", "chast-verify-resume.bin", 0, kFileResumePrefix, true,
                  chast::FileCode::IoError, kFileResumePrefix, 0);
        add_stage("resumed", "chast-verify-resume.bin", kFileResumePrefix, payload.size(),
                  true, chast::FileCode::Ok, payload.size(), kFileResumePrefix);
        // A folder upload: the host must create the relative chain below its
        // receive root and land the leaf there.
        add_stage("nested", "chast-verify-nested.bin", 0, payload.size(), false,
                  chast::FileCode::Ok, payload.size(), 0);
        file_stages.back().offer.relative_path = "chast-verify/nested";
        // The payload is honest; only the advertised digest is wrong. The host
        // can only discover that after the stream ends, so it accepts the
        // offer and refuses the finished file.
        FileProbeStage digest_stage;
        digest_stage.label = "digest";
        digest_stage.offer.transfer_id =
            kFileProbeId + static_cast<uint32_t>(file_stages.size());
        digest_stage.offer.name = "chast-verify-digest.bin";
        digest_stage.content = file_probe_content(kFileDigestBytes);
        digest_stage.offer.size = digest_stage.content.size();
        if (!chast::sha256(digest_stage.content.data(), digest_stage.content.size(),
                           digest_stage.offer.sha256)) {
            return fail("could not hash the digest probe payload");
        }
        digest_stage.offer.sha256[0] ^= 0xFF;
        digest_stage.send_to = digest_stage.content.size();
        digest_stage.result = chast::FileCode::IoError;
        digest_stage.result_received = digest_stage.content.size();
        file_stages.push_back(std::move(digest_stage));

        auto add_directory_stage = [&](const char* label, const std::string& name,
                                       const std::string& parent,
                                       chast::FileCode answer = chast::FileCode::Ok,
                                       bool expect_result = true) {
            FileProbeStage stage;
            stage.label = label;
            stage.offer.transfer_id =
                kFileProbeId + static_cast<uint32_t>(file_stages.size());
            stage.offer.name = name;
            stage.offer.relative_path = parent;
            stage.offer.directory = true;
            stage.answer = answer;
            stage.expect_result = expect_result;
            file_stages.push_back(std::move(stage));
        };
        // The selected root itself, an empty child two levels below it, and a
        // repeated root prove that metadata-only offers survive an otherwise
        // empty tree and that creating an existing directory is idempotent.
        add_directory_stage("empty-root", "chast-verify-empty", "");
        add_directory_stage("nested-empty", "leaf", "chast-verify-empty/parent");
        add_directory_stage("repeated-empty", "chast-verify-empty", "");

        // A mixed tree needs the parent before its zero-byte leaf, matching the
        // viewer's directory-first walk.
        add_directory_stage("mixed-root", "chast-verify-mixed", "");
        add_directory_stage("mixed-nested-empty", "empty", "chast-verify-mixed/tree");
        FileProbeStage zero_stage;
        zero_stage.label = "zero-byte";
        zero_stage.offer.transfer_id =
            kFileProbeId + static_cast<uint32_t>(file_stages.size());
        zero_stage.offer.name = "empty.bin";
        zero_stage.offer.relative_path = "chast-verify-mixed";
        std::array<uint8_t, 1> empty_byte{};
        if (!chast::sha256(empty_byte.data(), 0, zero_stage.offer.sha256)) {
            return fail("could not hash the empty-file probe payload");
        }
        file_stages.push_back(std::move(zero_stage));

        // The nested file above makes this leaf path a regular file. The host
        // must refuse the directory without converting or replacing it, and a
        // refusal has no FileResult.
        add_directory_stage("file-conflict", "chast-verify-nested.bin",
                            "chast-verify/nested", chast::FileCode::Refused, false);
    }
    auto advance_file_upload = [&]() -> bool {
        if (!stats.file_probe || file_step == FileStep::Done) {
            return true;
        }
        auto finish_stage = [&]() {
            ++file_stage_index;
            file_step = file_stage_index < file_stages.size() ? FileStep::Offer
                                                              : FileStep::Done;
        };
        if (file_step == FileStep::Offer) {
            const FileProbeStage& stage = file_stages[file_stage_index];
            if (chast::Error offered = session->offer_file(stage.offer); !offered.ok()) {
                ++stats.file_errors;
                stats.error = std::string("offer_file: ") + offered.to_string();
                return false;
            }
            ++stats.file_offers_sent;
            file_step = FileStep::WaitAnswer;
            if (!options.quiet) {
                std::printf("quic: offering %s (%llu bytes%s%s)\n", stage.offer.name.c_str(),
                            static_cast<unsigned long long>(stage.offer.size),
                            stage.offer.directory ? ", directory" : "",
                            stage.offer.resume ? ", resumable" : "");
            }
            return true;
        }
        const FileProbeStage& stage = file_stages[file_stage_index];
        chast::FileAnswer answer;
        while (session->take_file_answer(answer)) {
            ++stats.file_answers;
            stats.file_answer_codes.push_back(answer.code);
            stats.file_answer_offsets.push_back(answer.resume_offset);
            stats.file_answer_reasons.push_back(answer.reason);
            if (answer.transfer_id != stage.offer.transfer_id) {
                ++stats.file_errors;
                stats.error = "the host answered a transfer the probe did not offer";
                return false;
            }
            if (answer.code != stage.answer) {
                ++stats.file_errors;
                stats.error = std::string("the ") + stage.label + " offer was answered as " +
                              std::to_string(static_cast<int>(answer.code)) + ", expected " +
                              std::to_string(static_cast<int>(stage.answer)) +
                              (answer.reason.empty() ? std::string()
                                                     : ": " + answer.reason);
                return false;
            }
            if (answer.code != chast::FileCode::Ok) {
                if (answer.reason.empty()) {
                    ++stats.file_errors;
                    stats.error = std::string("the host refused the ") + stage.label +
                                  " offer without a reason";
                    return false;
                }
                if (!stage.expect_result) {
                    if (!options.quiet) {
                        std::printf("quic: host refused the %s folder as planned: %s\n",
                                    stage.label, answer.reason.c_str());
                    }
                    finish_stage();
                    return true;
                }
                file_step = FileStep::WaitResult;
                continue;
            }
            if (answer.resume_offset != stage.answer_offset) {
                ++stats.file_errors;
                stats.error = std::string("the ") + stage.label + " upload resumed at " +
                              std::to_string(answer.resume_offset) + " instead of " +
                              std::to_string(stage.answer_offset);
                return false;
            }
            if (stage.offer.directory) {
                // A metadata-only offer must never open a CFIL stream, including
                // through the public data/finish calls.
                const uint8_t probe_byte = 1;
                const chast::Error data = session->send_file_data(
                    stage.offer.transfer_id, &probe_byte, 1);
                const chast::Error finish =
                    session->finish_file_upload(stage.offer.transfer_id);
                if (data.status() != chast::Status::InvalidCall ||
                    finish.status() != chast::Status::InvalidCall) {
                    ++stats.file_errors;
                    stats.error = std::string("the ") + stage.label +
                                  " directory accepted file-stream calls";
                    return false;
                }
                file_step = FileStep::WaitResult;
                continue;
            }
            file_position = stage.send_from;
            file_step = FileStep::SendData;
        }
        if (file_step == FileStep::SendData) {
            while (file_position < stage.send_to) {
                const size_t chunk =
                    (std::min)(chast::kFileChunkBytes, stage.send_to - file_position);
                chast::Error sent = session->send_file_data(
                    stage.offer.transfer_id, stage.content.data() + file_position, chunk);
                if (!sent.ok()) {
                    ++stats.file_errors;
                    stats.error = "send_file_data: " + sent.to_string();
                    return false;
                }
                file_position += chunk;
                stats.file_bytes_sent += chunk;
            }
            if (chast::Error finished = session->finish_file_upload(stage.offer.transfer_id);
                !finished.ok()) {
                ++stats.file_errors;
                stats.error = "finish_file_upload: " + finished.to_string();
                return false;
            }
            file_step = FileStep::WaitResult;
        }
        chast::FileResult result;
        while (session->take_file_result(result)) {
            ++stats.file_results;
            stats.file_result_codes.push_back(result.code);
            stats.file_result_received.push_back(result.received);
            stats.file_result_reasons.push_back(result.reason);
            if (result.transfer_id != stage.offer.transfer_id) {
                ++stats.file_errors;
                stats.error = "the host reported a result for another transfer";
                return false;
            }
            if (result.code != stage.result || result.received != stage.result_received) {
                ++stats.file_errors;
                stats.error = std::string("the ") + stage.label + " upload ended as " +
                              std::to_string(static_cast<int>(result.code)) + " after " +
                              std::to_string(result.received) + " bytes, expected " +
                              std::to_string(static_cast<int>(stage.result)) + " after " +
                              std::to_string(stage.result_received);
                return false;
            }
            if (!options.quiet) {
                if (result.code == chast::FileCode::Ok) {
                    if (stage.offer.directory) {
                        std::printf("quic: host created the %s folder\n", stage.label);
                    } else {
                        std::printf("quic: host stored the %s file (%llu bytes)\n",
                                    stage.label,
                                    static_cast<unsigned long long>(result.received));
                    }
                } else {
                    std::printf("quic: host refused the %s upload as planned: %s\n",
                                stage.label, result.reason.c_str());
                }
            }
            finish_stage();
        }
        return true;
    };

    // ---- file download probe (verify --file-download) ----
    // The host offers one file through the same channel the upload uses, with
    // the roles reversed. The viewer accepts, collects the bytes in memory,
    // compares them with the offered digest and reports the result.
    stats.download_probe = options.file_download;
    bool download_have_offer = false;
    bool download_done = false;
    uint32_t download_id = 0;
    uint64_t download_size = 0;
    std::array<uint8_t, 32> download_digest{};
    std::vector<uint8_t> download_content;
    auto advance_file_download = [&]() -> bool {
        if (!stats.download_probe || download_done) {
            return true;
        }
        if (!download_have_offer) {
            chast::FileOffer offer;
            while (session->take_file_offer(offer)) {
                if (download_have_offer) {
                    continue;
                }
                if (!info.file_transfer_enabled) {
                    stats.download_error = "the host offered a file transfer it did not announce";
                    return false;
                }
                ++stats.download_offers;
                download_id = offer.transfer_id;
                download_size = offer.size;
                download_digest = offer.sha256;
                download_content.clear();
                download_have_offer = true;
                if (chast::Error answered =
                        session->send_file_answer(download_id, chast::FileCode::Ok);
                    !answered.ok()) {
                    stats.download_error = "send_file_answer: " + answered.to_string();
                    return false;
                }
                if (!options.quiet) {
                    std::printf("quic: accepting host download %s (%llu bytes)\n",
                                offer.name.c_str(),
                                static_cast<unsigned long long>(offer.size));
                }
            }
        }
        if (!download_have_offer) {
            return true;
        }
        while (true) {
            chast::FileChunk chunk;
            chast::Error received =
                session->receive_file_chunk(chunk, std::chrono::milliseconds(0));
            if (received.status() == chast::Status::WaitTimeout ||
                received.status() == chast::Status::Unavailable) {
                break;
            }
            if (!received.ok()) {
                stats.download_error = "receive_file_chunk: " + received.to_string();
                return false;
            }
            if (chunk.transfer_id != download_id) {
                continue;
            }
            if (chunk.offset != download_content.size()) {
                stats.download_error = "the host's download arrived out of order";
                return false;
            }
            download_content.insert(download_content.end(), chunk.data.begin(),
                                    chunk.data.end());
            stats.download_bytes += chunk.data.size();
        }
        chast::FileUploadState state;
        if (!session->file_upload_state(download_id, state)) {
            // The answer is on its way and the host has not opened the CFIL
            // stream yet; the transfer becomes visible when it does.
            return true;
        }
        if (!state.finished) {
            if (!state.error.empty()) {
                stats.download_error = "the download stream broke: " + state.error;
                return false;
            }
            return true;
        }
        stats.download_compressed = state.compressed;
        stats.download_wire_bytes = state.wire_bytes;
        bool ok = download_content.size() == download_size;
        std::array<uint8_t, 32> digest{};
        if (ok && !chast::sha256(download_content.data(), download_content.size(), digest)) {
            ok = false;
            stats.download_error = "could not hash the received file";
        } else if (ok && digest != download_digest) {
            ok = false;
            stats.download_error = "the received bytes do not match the offered digest";
        }
        const chast::FileCode code = ok ? chast::FileCode::Ok : chast::FileCode::DigestMismatch;
        if (chast::Error reported =
                session->send_file_result(download_id, code, download_content.size(),
                                          stats.download_error);
            !reported.ok()) {
            stats.download_error = "send_file_result: " + reported.to_string();
            return false;
        }
        stats.download_ok = ok;
        stats.download_finished = true;
        download_done = true;
        if (!options.quiet) {
            std::printf("quic: host download %s (%llu bytes)%s\n",
                        ok ? "verified" : "rejected",
                        static_cast<unsigned long long>(download_content.size()),
                        ok ? "" : (" reason: " + stats.download_error).c_str());
        }
        return ok;
    };

    // ---- shared-folder browse probe (verify --file-browse) ----
    // The viewer drives the browse channel against the in-process host: it
    // lists the seeded receive directory, walks into its subfolder, checks
    // that paths outside the shared folder are refused, then asks for one
    // seeded file and compares the bytes with the payload written before the
    // session started.
    stats.browse_probe = options.file_browse;
    enum class BrowseStep {
        ListRoot,
        HiddenView,
        ListNested,
        Escapes,
        Missing,
        Request,
        Receive,
        Upload,
        UploadAnswer,
        UploadResult,
        ReList,
        MakeFolder,
        MakeFolderAnswer,
        MakeChild,
        MakeChildAnswer,
        FolderList,
        Rename,
        RenameAnswer,
        RenameList,
        Remove,
        RemoveAnswer,
        RemoveList,
        Done,
    };
    BrowseStep browse_step = BrowseStep::ListRoot;
    uint32_t browse_request_id = 0;
    uint32_t browse_wait_id = 0;
    uint32_t browse_transfer_id = 0;
    bool browse_offer_taken = false;
    uint64_t browse_size = 0;
    std::array<uint8_t, 32> browse_digest{};
    std::vector<uint8_t> browse_content;
    // The viewer-to-host upload into the subfolder it just browsed.
    constexpr uint32_t kBrowseUploadId = 0x0B05E001u;
    constexpr size_t kBrowseUploadBytes = sizeof(kBrowseUploadText) - 1;
    bool browse_upload_answer = false;
    auto take_browse_list = [&](uint32_t expected, chast::FileListResult& out) {
        chast::FileListResult result;
        while (session->take_file_list_result(result)) {
            if (result.request_id == expected) {
                out = std::move(result);
                return true;
            }
        }
        return false;
    };
    auto take_browse_download = [&](uint32_t expected, chast::FileDownloadResult& out) {
        chast::FileDownloadResult answer;
        while (session->take_file_download_result(answer)) {
            if (answer.request_id == expected) {
                out = answer;
                return true;
            }
        }
        return false;
    };
    auto take_browse_op = [&](uint32_t expected, chast::FileOpResult& out) {
        chast::FileOpResult answer;
        while (session->take_file_op_result(answer)) {
            if (answer.request_id == expected) {
                out = std::move(answer);
                return true;
            }
        }
        return false;
    };
    auto browse_list_has = [](const chast::FileListResult& result, const std::string& name,
                              bool directory) {
        for (const chast::FileListEntry& entry : result.entries) {
            if (entry.name == name && entry.directory == directory) {
                return true;
            }
        }
        return false;
    };
    auto advance_file_browse = [&]() -> bool {
        if (!stats.browse_probe || browse_step == BrowseStep::Done) {
            return true;
        }
        if (browse_step == BrowseStep::ListRoot || browse_step == BrowseStep::HiddenView ||
            browse_step == BrowseStep::ListNested) {
            const bool root = browse_step == BrowseStep::ListRoot;
            const bool hidden_view = browse_step == BrowseStep::HiddenView;
            const bool at_root = root || hidden_view;
            if (browse_wait_id == 0) {
                browse_wait_id = ++browse_request_id;
                const chast::Error asked = session->request_file_list(
                    browse_wait_id, at_root ? "" : "nested", {}, hidden_view);
                if (!asked.ok()) {
                    stats.browse_error = "request_file_list: " + asked.to_string();
                    return false;
                }
                return true;
            }
            chast::FileListResult result;
            if (!take_browse_list(browse_wait_id, result)) {
                return true;
            }
            browse_wait_id = 0;
            if (result.code != chast::FileCode::Ok) {
                stats.browse_error =
                    std::string("the host refused to list ") +
                    (at_root ? "." : "nested") + ": " + result.reason;
                return false;
            }
            bool seeded_file = false;
            bool seeded_dir = false;
            bool hidden_file = false;
            for (const chast::FileListEntry& entry : result.entries) {
                if (entry.name.empty() ||
                    entry.name.find_first_of("/\\") != std::string::npos) {
                    stats.browse_error = "a listed name was empty or carried a separator";
                    return false;
                }
                if (at_root && entry.name == "chast-verify-browse.bin" && !entry.directory &&
                    entry.size == kFileProbeBytes) {
                    seeded_file = true;
                }
                if (at_root && entry.name == "nested" && entry.directory) {
                    seeded_dir = true;
                }
                if (!at_root && entry.name == "inner.txt" && !entry.directory &&
                    entry.size == sizeof(kBrowseNestedText) - 1) {
                    seeded_file = true;
                }
                if (entry.name == kBrowseHiddenName && !entry.directory &&
                    entry.size == sizeof(kBrowseHiddenText) - 1) {
                    hidden_file = true;
                }
            }
            if (result.truncated) {
                stats.browse_error = "the host truncated a listing of the seeded tree";
                return false;
            }
            if (root) {
                stats.browse_root_entries = result.entries.size();
                if (!seeded_file || !seeded_dir) {
                    stats.browse_error =
                        "the root listing did not carry the seeded file and folder";
                    return false;
                }
                if (hidden_file) {
                    stats.browse_error = "the default listing carried the hidden file";
                    return false;
                }
                browse_step = BrowseStep::HiddenView;
            } else if (hidden_view) {
                if (!seeded_file || !seeded_dir || !hidden_file) {
                    stats.browse_error =
                        "the hidden view did not carry the seeded hidden file";
                    return false;
                }
                stats.browse_hidden_ok = true;
                browse_step = BrowseStep::ListNested;
            } else {
                stats.browse_nested_entries = result.entries.size();
                if (!seeded_file) {
                    stats.browse_error = "the subfolder listing did not carry the seeded file";
                    return false;
                }
                stats.browse_list_ok = true;
                browse_step = BrowseStep::Escapes;
            }
            return true;
        }
        if (browse_step == BrowseStep::Escapes) {
            // The protocol makers reject `..` components and absolute paths
            // before they reach the wire; the host resolves every accepted
            // path inside its receive directory again. Both layers must
            // refuse, and the session must stay usable afterwards.
            const chast::Error list_dotdot =
                session->request_file_list(++browse_request_id, "../escape");
            const chast::Error list_absolute =
                session->request_file_list(++browse_request_id, "C:/Windows");
            const chast::Error load_dotdot =
                session->request_file_download(++browse_request_id, "../escape.bin");
            const chast::Error load_absolute =
                session->request_file_download(++browse_request_id, "C:/Windows/win.ini");
            if (list_dotdot.status() != chast::Status::InvalidCall ||
                list_absolute.status() != chast::Status::InvalidCall ||
                load_dotdot.status() != chast::Status::InvalidCall ||
                load_absolute.status() != chast::Status::InvalidCall) {
                stats.browse_error = "the viewer accepted a path outside the shared folder";
                return false;
            }
            stats.browse_negative_ok = true;
            browse_step = BrowseStep::Missing;
            return true;
        }
        if (browse_step == BrowseStep::Missing || browse_step == BrowseStep::Request) {
            const bool missing = browse_step == BrowseStep::Missing;
            if (browse_wait_id == 0) {
                browse_wait_id = ++browse_request_id;
                const chast::Error asked = session->request_file_download(
                    browse_wait_id, missing ? "missing.bin" : "chast-verify-browse.bin");
                if (!asked.ok()) {
                    stats.browse_error = "request_file_download: " + asked.to_string();
                    return false;
                }
                return true;
            }
            chast::FileDownloadResult answer;
            if (!take_browse_download(browse_wait_id, answer)) {
                return true;
            }
            browse_wait_id = 0;
            if (missing) {
                if (answer.code != chast::FileCode::NotFound || answer.transfer_id != 0) {
                    stats.browse_error = "a missing file was not answered with NotFound";
                    return false;
                }
                browse_step = BrowseStep::Request;
                return true;
            }
            if (answer.code != chast::FileCode::Ok || answer.transfer_id == 0) {
                stats.browse_error =
                    "the host refused the seeded download: " + answer.reason;
                return false;
            }
            // The answer names the transfer the following FileOffer must use;
            // that is what ties the listing request to the streamed file.
            browse_transfer_id = answer.transfer_id;
            browse_step = BrowseStep::Receive;
            return true;
        }
        if (browse_step == BrowseStep::Receive) {
            if (!browse_offer_taken) {
                chast::FileOffer offer;
                if (!session->take_file_offer(offer)) {
                    return true;
                }
                if (offer.transfer_id != browse_transfer_id) {
                    stats.browse_error =
                        "the host offered a different transfer than it answered";
                    return false;
                }
                browse_offer_taken = true;
                browse_size = offer.size;
                browse_digest = offer.sha256;
                browse_content.clear();
                const chast::Error answered =
                    session->send_file_answer(browse_transfer_id, chast::FileCode::Ok);
                if (!answered.ok()) {
                    stats.browse_error = "send_file_answer: " + answered.to_string();
                    return false;
                }
            }
            while (true) {
                chast::FileChunk chunk;
                const chast::Error received =
                    session->receive_file_chunk(chunk, std::chrono::milliseconds(0));
                if (received.status() == chast::Status::WaitTimeout ||
                    received.status() == chast::Status::Unavailable) {
                    break;
                }
                if (!received.ok()) {
                    stats.browse_error = "receive_file_chunk: " + received.to_string();
                    return false;
                }
                if (chunk.transfer_id != browse_transfer_id) {
                    continue;
                }
                if (chunk.offset != browse_content.size()) {
                    stats.browse_error = "the downloaded bytes arrived out of order";
                    return false;
                }
                browse_content.insert(browse_content.end(), chunk.data.begin(),
                                      chunk.data.end());
                stats.browse_bytes += chunk.data.size();
            }
            chast::FileUploadState state;
            if (!session->file_upload_state(browse_transfer_id, state)) {
                return true;
            }
            if (!state.finished) {
                if (!state.error.empty()) {
                    stats.browse_error = "the download stream broke: " + state.error;
                    return false;
                }
                return true;
            }
            std::array<uint8_t, 32> digest{};
            if (browse_size != kFileProbeBytes ||
                browse_content.size() != browse_size ||
                !chast::sha256(browse_content.data(), browse_content.size(), digest) ||
                digest != browse_digest) {
                stats.browse_error = "the downloaded bytes did not match the seeded file";
                return false;
            }
            const chast::Error reported = session->send_file_result(
                browse_transfer_id, chast::FileCode::Ok, browse_content.size(), "");
            if (!reported.ok()) {
                stats.browse_error = "send_file_result: " + reported.to_string();
                return false;
            }
            stats.browse_download_ok = true;
            browse_step = BrowseStep::Upload;
            if (!options.quiet) {
                std::printf(
                    "quic: browsed %llu + %llu entries and downloaded %llu bytes\n",
                    static_cast<unsigned long long>(stats.browse_root_entries),
                    static_cast<unsigned long long>(stats.browse_nested_entries),
                    static_cast<unsigned long long>(browse_content.size()));
            }
            return true;
        }
        if (browse_step == BrowseStep::Upload) {
            // Upload into the subfolder just listed, the way the browser's
            // "upload here" button does: the same FileOffer, with the browsed
            // folder as the relative path below the host's receive root.
            if (!info.file_transfer_enabled) {
                stats.browse_error = "the host did not announce file transfer";
                return false;
            }
            chast::FileOffer offer;
            offer.transfer_id = kBrowseUploadId;
            offer.name = kBrowseUploadName;
            offer.size = kBrowseUploadBytes;
            offer.relative_path = "nested";
            if (!chast::sha256(reinterpret_cast<const uint8_t*>(kBrowseUploadText),
                               kBrowseUploadBytes, offer.sha256)) {
                stats.browse_error = "could not hash the browse upload";
                return false;
            }
            if (chast::Error offered = session->offer_file(offer); !offered.ok()) {
                stats.browse_error = "offer_file: " + offered.to_string();
                return false;
            }
            browse_step = BrowseStep::UploadAnswer;
            return true;
        }
        if (browse_step == BrowseStep::UploadAnswer) {
            chast::FileAnswer answer;
            while (session->take_file_answer(answer)) {
                if (answer.transfer_id != kBrowseUploadId) {
                    continue;
                }
                if (answer.code != chast::FileCode::Ok) {
                    stats.browse_error =
                        "the host refused the upload into the browsed folder: " + answer.reason;
                    return false;
                }
                browse_upload_answer = true;
            }
            if (!browse_upload_answer) {
                return true;
            }
            const chast::Error sent = session->send_file_data(
                kBrowseUploadId, reinterpret_cast<const uint8_t*>(kBrowseUploadText),
                kBrowseUploadBytes);
            if (!sent.ok()) {
                stats.browse_error = "send_file_data: " + sent.to_string();
                return false;
            }
            if (chast::Error finished = session->finish_file_upload(kBrowseUploadId);
                !finished.ok()) {
                stats.browse_error = "finish_file_upload: " + finished.to_string();
                return false;
            }
            browse_step = BrowseStep::UploadResult;
            return true;
        }
        if (browse_step == BrowseStep::UploadResult) {
            chast::FileResult result;
            while (session->take_file_result(result)) {
                if (result.transfer_id != kBrowseUploadId) {
                    continue;
                }
                if (result.code != chast::FileCode::Ok ||
                    result.received != kBrowseUploadBytes) {
                    stats.browse_error =
                        "the host refused the upload into the browsed folder: " + result.reason;
                    return false;
                }
                browse_step = BrowseStep::ReList;
                return true;
            }
            return true;
        }
        if (browse_step == BrowseStep::ReList) {
            // The uploaded file must show up in a fresh listing of the folder,
            // which is what the panel refresh does after the queue drains.
            if (browse_wait_id == 0) {
                browse_wait_id = ++browse_request_id;
                const chast::Error asked =
                    session->request_file_list(browse_wait_id, "nested");
                if (!asked.ok()) {
                    stats.browse_error = "request_file_list: " + asked.to_string();
                    return false;
                }
                return true;
            }
            chast::FileListResult result;
            if (!take_browse_list(browse_wait_id, result)) {
                return true;
            }
            browse_wait_id = 0;
            if (result.code != chast::FileCode::Ok) {
                stats.browse_error =
                    "the host refused to list nested after the upload: " + result.reason;
                return false;
            }
            bool found = false;
            for (const chast::FileListEntry& entry : result.entries) {
                if (!entry.directory && entry.name == kBrowseUploadName &&
                    entry.size == kBrowseUploadBytes) {
                    found = true;
                }
            }
            if (!found) {
                stats.browse_error =
                    "the upload did not appear in the browsed folder";
                return false;
            }
            stats.browse_upload_ok = true;
            browse_step = BrowseStep::MakeFolder;
            if (!options.quiet) {
                std::printf("quic: uploaded %llu bytes into the browsed folder\n",
                            static_cast<unsigned long long>(kBrowseUploadBytes));
            }
            return true;
        }
        // File management below the browsed subfolder: create one folder and
        // a child inside it, rename the parent, then remove the non-empty
        // parent with the recursive operation, checking a fresh listing after
        // each answer. The names are unique to this run and cleaned up even on
        // a failure because the last step removes whatever survived.
        if (browse_step == BrowseStep::MakeFolder) {
            browse_wait_id = ++browse_request_id;
            const chast::Error asked =
                session->request_file_op(browse_wait_id, chast::FileOperation::MakeDirectory,
                                         "nested/probe-folder", "");
            if (!asked.ok()) {
                stats.browse_error = "request_file_op: " + asked.to_string();
                return false;
            }
            browse_step = BrowseStep::MakeFolderAnswer;
            return true;
        }
        if (browse_step == BrowseStep::MakeFolderAnswer) {
            chast::FileOpResult answer;
            if (!take_browse_op(browse_wait_id, answer)) {
                return true;
            }
            browse_wait_id = 0;
            if (answer.code != chast::FileCode::Ok) {
                stats.browse_error = "the host refused to create a folder: " + answer.reason;
                return false;
            }
            stats.browse_folder_ok = true;
            browse_step = BrowseStep::MakeChild;
            return true;
        }
        if (browse_step == BrowseStep::MakeChild) {
            browse_wait_id = ++browse_request_id;
            const chast::Error asked =
                session->request_file_op(browse_wait_id, chast::FileOperation::MakeDirectory,
                                         "nested/probe-folder/child", "");
            if (!asked.ok()) {
                stats.browse_error = "request_file_op: " + asked.to_string();
                return false;
            }
            browse_step = BrowseStep::MakeChildAnswer;
            return true;
        }
        if (browse_step == BrowseStep::MakeChildAnswer) {
            chast::FileOpResult answer;
            if (!take_browse_op(browse_wait_id, answer)) {
                return true;
            }
            browse_wait_id = 0;
            if (answer.code != chast::FileCode::Ok) {
                stats.browse_error =
                    "the host refused to create the child folder: " + answer.reason;
                return false;
            }
            browse_step = BrowseStep::FolderList;
            return true;
        }
        if (browse_step == BrowseStep::FolderList ||
            browse_step == BrowseStep::RenameList ||
            browse_step == BrowseStep::RemoveList) {
            if (browse_wait_id == 0) {
                browse_wait_id = ++browse_request_id;
                const chast::Error asked =
                    session->request_file_list(browse_wait_id, "nested");
                if (!asked.ok()) {
                    stats.browse_error = "request_file_list: " + asked.to_string();
                    return false;
                }
                return true;
            }
            chast::FileListResult result;
            if (!take_browse_list(browse_wait_id, result)) {
                return true;
            }
            browse_wait_id = 0;
            if (result.code != chast::FileCode::Ok) {
                stats.browse_error = "the host refused to list nested: " + result.reason;
                return false;
            }
            if (browse_step == BrowseStep::FolderList) {
                if (!browse_list_has(result, "probe-folder", true)) {
                    stats.browse_error = "the new folder did not appear in the listing";
                    return false;
                }
                browse_step = BrowseStep::Rename;
                return true;
            }
            if (browse_step == BrowseStep::RenameList) {
                if (!browse_list_has(result, "probe-renamed", true) ||
                    browse_list_has(result, "probe-folder", true)) {
                    stats.browse_error = "the rename did not reach the listing";
                    return false;
                }
                browse_step = BrowseStep::Remove;
                return true;
            }
            if (browse_list_has(result, "probe-renamed", true)) {
                stats.browse_error = "the removed folder is still listed";
                return false;
            }
            browse_step = BrowseStep::Done;
            if (!options.quiet) {
                std::printf("quic: created, renamed and recursively removed a folder below the "
                            "browsed one\n");
            }
            return true;
        }
        if (browse_step == BrowseStep::Rename) {
            browse_wait_id = ++browse_request_id;
            const chast::Error asked =
                session->request_file_op(browse_wait_id, chast::FileOperation::Rename,
                                         "nested/probe-folder", "probe-renamed");
            if (!asked.ok()) {
                stats.browse_error = "request_file_op: " + asked.to_string();
                return false;
            }
            browse_step = BrowseStep::RenameAnswer;
            return true;
        }
        if (browse_step == BrowseStep::RenameAnswer) {
            chast::FileOpResult answer;
            if (!take_browse_op(browse_wait_id, answer)) {
                return true;
            }
            browse_wait_id = 0;
            if (answer.code != chast::FileCode::Ok) {
                stats.browse_error = "the host refused to rename the folder: " + answer.reason;
                return false;
            }
            stats.browse_rename_ok = true;
            browse_step = BrowseStep::RenameList;
            return true;
        }
        if (browse_step == BrowseStep::Remove) {
            browse_wait_id = ++browse_request_id;
            const chast::Error asked =
                session->request_file_op(browse_wait_id, chast::FileOperation::RemoveTree,
                                         "nested/probe-renamed", "");
            if (!asked.ok()) {
                stats.browse_error = "request_file_op: " + asked.to_string();
                return false;
            }
            browse_step = BrowseStep::RemoveAnswer;
            return true;
        }
        if (browse_step == BrowseStep::RemoveAnswer) {
            chast::FileOpResult answer;
            if (!take_browse_op(browse_wait_id, answer)) {
                return true;
            }
            browse_wait_id = 0;
            if (answer.code != chast::FileCode::Ok) {
                stats.browse_error = "the host refused to remove the folder: " + answer.reason;
                return false;
            }
            stats.browse_remove_ok = true;
            browse_step = BrowseStep::RemoveList;
            return true;
        }
        return true;
    };

    // ---- port forward probe (verify --port-forward) ----
    // The viewer registers the loopback TCP echo endpoint this process started,
    // opens one connection through the host's relay and pushes a payload that
    // spans several chunks. The host dials real TCP behind the session; the
    // echoed bytes that come back match the payload exactly.
    stats.port_forward_probe = options.port_forward || options.port_forward_denied;
    stats.port_forward_denied = options.port_forward_denied;
    enum class ForwardStep { Request, WaitResult, Open, WaitOpen, Send, WaitEcho, Done };
    ForwardStep forward_step = ForwardStep::Request;
    chast::PortForwardHandle forward_handle = 0;
    std::vector<uint8_t> forward_payload;
    std::vector<uint8_t> forward_received;
    size_t forward_sent = 0;
    bool forward_eof = false;
    if (stats.port_forward_denied) {
        // The denial probe only makes sense against a host that kept the gate
        // closed; an announcement here would mean the host ignored its setting.
        if (info.port_forward_enabled) {
            return fail("the server announced port forwarding although it is off");
        }
    } else if (stats.port_forward_probe) {
        if (!info.port_forward_enabled) {
            return fail("the server did not announce port forwarding "
                        "(serve --allow-port-forward)");
        }
        if (options.forward_host.empty() || options.forward_port == 0) {
            return fail("the port-forward probe has no target");
        }
        forward_payload = file_probe_content(kPortForwardProbeBytes);
    }
    auto drain_forward_echo = [&]() -> bool {
        while (!forward_eof) {
            std::vector<uint8_t> data;
            const chast::Error received = session->receive_port_forward_data(
                forward_handle, data, std::chrono::milliseconds(0));
            if (received.status() == chast::Status::WaitTimeout) {
                break;
            }
            if (received.status() == chast::Status::Unavailable) {
                // Everything queued before the FIN has been handed over, so the
                // WaitEcho step can compare the total.
                forward_eof = true;
                break;
            }
            if (!received.ok()) {
                stats.forward_error =
                    "receive_port_forward_data: " + received.to_string();
                return false;
            }
            if (data.empty()) {
                break;
            }
            forward_received.insert(forward_received.end(), data.begin(), data.end());
            stats.forward_bytes_received = forward_received.size();
        }
        return true;
    };
    auto advance_port_forward = [&]() -> bool {
        if (!stats.port_forward_probe || forward_step == ForwardStep::Done) {
            return true;
        }
        if (stats.port_forward_denied) {
            // With the gate closed the refusal happens before anything reaches
            // the wire; the session must keep running afterwards.
            const chast::Error requested = session->request_port_forward(
                kPortForwardProbeId, "127.0.0.1", 9);
            if (requested.status() != chast::Status::PermissionDenied) {
                stats.forward_error =
                    requested.ok()
                        ? "the viewer registered a forward although the host never "
                          "announced port forwarding"
                        : "request_port_forward failed unexpectedly: " +
                              requested.to_string();
                return false;
            }
            if (!options.quiet) {
                std::printf("quic: port-forward refusal as expected: %s\n",
                            requested.message().c_str());
            }
            stats.forward_denied_ok = true;
            forward_step = ForwardStep::Done;
            return true;
        }
        if (forward_step == ForwardStep::Request) {
            if (chast::Error requested = session->request_port_forward(
                    kPortForwardProbeId, options.forward_host, options.forward_port);
                !requested.ok()) {
                stats.forward_error = "request_port_forward: " + requested.to_string();
                return false;
            }
            forward_step = ForwardStep::WaitResult;
            if (!options.quiet) {
                std::printf("quic: registering forward target %s:%u\n",
                            options.forward_host.c_str(),
                            static_cast<unsigned>(options.forward_port));
            }
            return true;
        }
        if (forward_step == ForwardStep::WaitResult) {
            chast::PortForwardResult result;
            while (session->take_port_forward_result(result)) {
                if (result.forward_id != kPortForwardProbeId) {
                    continue;
                }
                stats.forward_code = result.code;
                stats.forward_reason = result.reason;
                if (result.code != chast::PortForwardCode::Ok) {
                    stats.forward_error =
                        "the host refused the forward target" +
                        (result.reason.empty() ? std::string() : ": " + result.reason);
                    return false;
                }
                forward_step = ForwardStep::Open;
            }
            return true;
        }
        if (forward_step == ForwardStep::Open) {
            if (chast::Error opened = session->open_port_forward_connection(
                    kPortForwardProbeId, kPortForwardProbeConnection, forward_handle);
                !opened.ok()) {
                stats.forward_error = "open_port_forward_connection: " + opened.to_string();
                return false;
            }
            forward_step = ForwardStep::WaitOpen;
            return true;
        }
        if (forward_step == ForwardStep::WaitOpen) {
            const chast::Error attached = session->wait_port_forward_connection(
                forward_handle, std::chrono::milliseconds(0));
            if (attached.status() == chast::Status::WaitTimeout) {
                return true;
            }
            if (!attached.ok()) {
                stats.forward_error =
                    "the host did not attach the forward: " + attached.to_string();
                return false;
            }
            forward_step = ForwardStep::Send;
            return true;
        }
        if (forward_step == ForwardStep::Send) {
            while (forward_sent < forward_payload.size()) {
                const size_t remaining = forward_payload.size() - forward_sent;
                const size_t chunk = remaining > chast::kMaxPortForwardChunkBytes
                                         ? chast::kMaxPortForwardChunkBytes
                                         : remaining;
                const chast::Error sent = session->send_port_forward_data(
                    forward_handle, forward_payload.data() + forward_sent, chunk,
                    std::chrono::milliseconds(0));
                if (sent.status() == chast::Status::WaitTimeout) {
                    break;
                }
                if (!sent.ok()) {
                    stats.forward_error = "send_port_forward_data: " + sent.to_string();
                    return false;
                }
                forward_sent += chunk;
                stats.forward_bytes_sent = forward_sent;
            }
            if (!drain_forward_echo()) {
                return false;
            }
            if (forward_sent == forward_payload.size()) {
                if (chast::Error finished = session->finish_port_forward(forward_handle);
                    !finished.ok()) {
                    stats.forward_error = "finish_port_forward: " + finished.to_string();
                    return false;
                }
                forward_step = ForwardStep::WaitEcho;
            }
            return true;
        }
        if (!drain_forward_echo()) {
            return false;
        }
        if (forward_eof) {
            if (forward_received != forward_payload) {
                stats.forward_error =
                    "the echoed bytes do not match the payload (" +
                    std::to_string(forward_received.size()) + " of " +
                    std::to_string(forward_payload.size()) + " bytes)";
                return false;
            }
            stats.forward_echo_ok = true;
            session->close_port_forward(forward_handle);
            forward_handle = 0;
            forward_step = ForwardStep::Done;
            if (!options.quiet) {
                std::printf("quic: port forward echoed %llu bytes over real TCP\n",
                            static_cast<unsigned long long>(forward_received.size()));
            }
        }
        return true;
    };

    // ---- terminal probe (verify --terminal) ----
    // The viewer asks the in-process host for a console, types two lines and
    // waits for the shell's own echo of the marker. The host side is the real
    // ConPTY relay, so a passing run proves the whole path.
    stats.terminal_probe = options.terminal || options.terminal_denied;
    stats.terminal_denied = options.terminal_denied;
    enum class TerminalStep { Request, WaitResult, Open, Typing, WaitEnd, Done };
    TerminalStep terminal_step = TerminalStep::Request;
    std::string terminal_output;
    std::string terminal_input = "echo ";
    terminal_input += kTerminalProbeMarker;
    terminal_input += "\r\nexit\r\n";
    bool terminal_ended = false;
    bool terminal_stop_seen = false;
    // The typed line already ends with `exit`, so the shell closes the console
    // on its own. EOF is only the fallback for a shell that ignores it.
    bool terminal_input_finished = false;
    std::chrono::steady_clock::time_point terminal_typed_at;
    if (stats.terminal_denied) {
        if (info.terminal_enabled) {
            return fail("the server announced remote terminals although they are off");
        }
    } else if (stats.terminal_probe && !info.terminal_enabled) {
        return fail("the server did not announce remote terminals "
                    "(serve --allow-terminal)");
    }
    auto drain_terminal = [&]() {
        for (;;) {
            std::vector<uint8_t> data;
            bool ended = false;
            const bool got = session->take_terminal_output(kTerminalProbeId, data, ended);
            if (got) {
                terminal_output.append(data.begin(), data.end());
                stats.terminal_output_bytes = terminal_output.size();
            }
            if (ended) {
                terminal_ended = true;
            }
            if (!got || ended) {
                break;
            }
        }
        chast::TerminalStop stop;
        while (session->take_terminal_stop(stop)) {
            if (stop.terminal_id != kTerminalProbeId) {
                continue;
            }
            terminal_stop_seen = true;
            stats.terminal_stop_code = stop.code;
            stats.terminal_stop_reason = stop.reason;
        }
    };
    auto advance_terminal = [&]() -> bool {
        if (!stats.terminal_probe || terminal_step == TerminalStep::Done) {
            return true;
        }
        if (stats.terminal_denied) {
            // The gate is checked before anything reaches the wire; the
            // session must keep streaming afterwards.
            const chast::Error requested =
                session->request_terminal(kTerminalProbeId, 80, 24);
            if (requested.status() != chast::Status::PermissionDenied) {
                stats.terminal_error =
                    requested.ok()
                        ? "the viewer opened a terminal although the host never "
                          "announced one"
                        : "request_terminal failed unexpectedly: " +
                              requested.to_string();
                return false;
            }
            if (!options.quiet) {
                std::printf("quic: terminal refusal as expected: %s\n",
                            requested.message().c_str());
            }
            stats.terminal_denied_ok = true;
            terminal_step = TerminalStep::Done;
            return true;
        }
        if (terminal_step == TerminalStep::Request) {
            if (chast::Error requested = session->request_terminal(
                    kTerminalProbeId, kTerminalProbeColumns, kTerminalProbeRows);
                !requested.ok()) {
                stats.terminal_error = "request_terminal: " + requested.to_string();
                return false;
            }
            terminal_step = TerminalStep::WaitResult;
            if (!options.quiet) {
                std::printf("quic: asking for a %ux%u terminal\n",
                            static_cast<unsigned>(kTerminalProbeColumns),
                            static_cast<unsigned>(kTerminalProbeRows));
            }
            return true;
        }
        if (terminal_step == TerminalStep::WaitResult) {
            chast::TerminalResult result;
            while (session->take_terminal_result(result)) {
                if (result.terminal_id != kTerminalProbeId) {
                    continue;
                }
                stats.terminal_code = result.code;
                stats.terminal_reason = result.reason;
                if (result.code != chast::TerminalCode::Ok) {
                    stats.terminal_error =
                        "the host refused the terminal" +
                        (result.reason.empty() ? std::string() : ": " + result.reason);
                    return false;
                }
                terminal_step = TerminalStep::Open;
            }
            return true;
        }
        if (terminal_step == TerminalStep::Open) {
            if (chast::Error opened = session->open_terminal_input(kTerminalProbeId);
                !opened.ok()) {
                stats.terminal_error = "open_terminal_input: " + opened.to_string();
                return false;
            }
            terminal_step = TerminalStep::Typing;
            return true;
        }
        if (terminal_step == TerminalStep::Typing) {
            const chast::Error sent = session->send_terminal_input(
                kTerminalProbeId, reinterpret_cast<const uint8_t*>(terminal_input.data()),
                terminal_input.size(), std::chrono::milliseconds(0));
            if (sent.status() == chast::Status::WaitTimeout) {
                return true;
            }
            if (!sent.ok()) {
                stats.terminal_error = "send_terminal_input: " + sent.to_string();
                return false;
            }
            terminal_typed_at = std::chrono::steady_clock::now();
            terminal_step = TerminalStep::WaitEnd;
            return true;
        }
        if (!terminal_input_finished &&
            std::chrono::steady_clock::now() - terminal_typed_at >
                std::chrono::milliseconds(1500)) {
            session->finish_terminal_input(kTerminalProbeId);
            terminal_input_finished = true;
        }
        drain_terminal();
        if (!terminal_ended || !terminal_stop_seen) {
            return true;
        }
        size_t marker_count = 0;
        for (size_t at = terminal_output.find(kTerminalProbeMarker); at != std::string::npos;
             at = terminal_output.find(kTerminalProbeMarker, at + 1)) {
            ++marker_count;
        }
        // One occurrence is only the console echoing the typed line; the
        // command has run once the shell prints it as well.
        stats.terminal_marker_ok = marker_count >= 2;
        if (!stats.terminal_marker_ok) {
            stats.terminal_error =
                "the console output does not carry the marker twice (" +
                std::to_string(marker_count) + " seen in " +
                std::to_string(terminal_output.size()) + " bytes)";
            return false;
        }
        if (stats.terminal_stop_code != chast::TerminalCode::Ok) {
            stats.terminal_error =
                "the host ended the terminal with code " +
                std::to_string(static_cast<unsigned>(stats.terminal_stop_code)) +
                (stats.terminal_stop_reason.empty() ? std::string()
                                                    : ": " + stats.terminal_stop_reason);
            return false;
        }
        session->close_terminal(kTerminalProbeId);
        terminal_step = TerminalStep::Done;
        if (!options.quiet) {
            std::printf("quic: terminal printed %llu bytes and the shell exited cleanly\n",
                        static_cast<unsigned long long>(stats.terminal_output_bytes));
        }
        return true;
    };

    // ---- camera probe (verify --camera / --camera-denied) ----
    // The viewer lists the in-process host's cameras and, when one exists,
    // opens it and requires a few hardware-encoded access units on CCAM before
    // stopping it. A machine without a camera still proves the list round-trip;
    // the stream half is skipped because the enumeration is empty.
    stats.camera_probe = options.camera || options.camera_denied;
    stats.camera_denied = options.camera_denied;
    enum class CameraStep { List, WaitList, Start, WaitResult, Frames, Stop, Done };
    CameraStep camera_step = CameraStep::List;
    chast::CameraList camera_list;
    std::chrono::steady_clock::time_point camera_step_started =
        std::chrono::steady_clock::now();
    if (stats.camera_denied) {
        if (info.camera_enabled) {
            return fail("the server announced cameras although they are off");
        }
    } else if (stats.camera_probe && !info.camera_enabled) {
        return fail("the server did not announce cameras (serve --allow-camera)");
    }
    auto drain_camera = [&]() -> bool {
        chast::CameraList list;
        while (session->take_camera_list(list)) {
            stats.camera_count = list.cameras.size();
            if (list.code != chast::CameraCode::Ok) {
                stats.camera_error =
                    "the host refused the camera list" +
                    (list.reason.empty() ? std::string() : ": " + list.reason);
                return false;
            }
            stats.camera_list_ok = true;
            camera_list = list;
            if (list.cameras.empty()) {
                camera_step = CameraStep::Done;
            } else {
                stats.camera_id = list.cameras.front().id;
                camera_step = CameraStep::Start;
            }
        }
        chast::CameraResult result;
        while (session->take_camera_result(result)) {
            if (result.camera_id != stats.camera_id) {
                continue;
            }
            if (result.code != chast::CameraCode::Ok) {
                stats.camera_error =
                    "the host refused camera " +
                    std::to_string(static_cast<unsigned>(result.camera_id)) +
                    (result.reason.empty() ? std::string() : ": " + result.reason);
                return false;
            }
            camera_step = CameraStep::Frames;
            camera_step_started = std::chrono::steady_clock::now();
        }
        return true;
    };
    auto receive_camera = [&]() -> bool {
        chast::FrameHeader header;
        std::vector<uint8_t> payload;
        const chast::Error received = session->receive_camera_frame(
            header, payload, std::chrono::milliseconds(0));
        if (received.status() == chast::Status::WaitTimeout) {
            return true;
        }
        if (!received.ok()) {
            if (camera_step == CameraStep::Stop &&
                received.status() == chast::Status::Unavailable) {
                stats.camera_stop_ok = true;
                camera_step = CameraStep::Done;
                return true;
            }
            stats.camera_error = "receive_camera_frame: " + received.to_string();
            return false;
        }
        if (payload.size() != header.payload_size) {
            stats.camera_error = "a camera frame carries " +
                                 std::to_string(payload.size()) + " bytes but its header says " +
                                 std::to_string(header.payload_size);
            return false;
        }
        if (chast::crc32(payload.data(), payload.size()) != header.payload_crc32) {
            stats.camera_error = "a camera frame fails its CRC";
            return false;
        }
        ++stats.camera_frames;
        stats.camera_bytes += payload.size();
        stats.camera_width = header.width;
        stats.camera_height = header.height;
        if (stats.camera_frames >= kCameraProbeFrames && camera_step == CameraStep::Frames) {
            if (chast::Error stopped = session->request_camera_stop(); !stopped.ok()) {
                stats.camera_error = "request_camera_stop: " + stopped.to_string();
                return false;
            }
            camera_step = CameraStep::Stop;
            camera_step_started = std::chrono::steady_clock::now();
        }
        return true;
    };
    auto advance_camera = [&]() -> bool {
        if (!stats.camera_probe || camera_step == CameraStep::Done) {
            return true;
        }
        if (stats.camera_denied) {
            const chast::Error requested = session->request_camera_list();
            if (requested.status() != chast::Status::PermissionDenied) {
                stats.camera_error =
                    requested.ok()
                        ? "the viewer listed cameras although the host never "
                          "announced them"
                        : "request_camera_list failed unexpectedly: " +
                              requested.to_string();
                return false;
            }
            if (!options.quiet) {
                std::printf("quic: camera refusal as expected: %s\n",
                            requested.message().c_str());
            }
            stats.camera_denied_ok = true;
            camera_step = CameraStep::Done;
            return true;
        }
        if (camera_step == CameraStep::List) {
            if (chast::Error requested = session->request_camera_list(); !requested.ok()) {
                stats.camera_error = "request_camera_list: " + requested.to_string();
                return false;
            }
            camera_step = CameraStep::WaitList;
            camera_step_started = std::chrono::steady_clock::now();
            if (!options.quiet) {
                std::printf("quic: asking the host for its cameras\n");
            }
            return true;
        }
        if (camera_step == CameraStep::WaitList) {
            if (!drain_camera()) {
                return false;
            }
            if (camera_step == CameraStep::WaitList &&
                std::chrono::steady_clock::now() - camera_step_started >
                    std::chrono::milliseconds(5000)) {
                stats.camera_error = "the host did not answer the camera list";
                return false;
            }
            return true;
        }
        if (camera_step == CameraStep::Start) {
            if (chast::Error started = session->request_camera_start(stats.camera_id);
                !started.ok()) {
                stats.camera_error = "request_camera_start: " + started.to_string();
                return false;
            }
            camera_step = CameraStep::WaitResult;
            camera_step_started = std::chrono::steady_clock::now();
            if (!options.quiet) {
                std::printf("quic: opening camera %u (%s)\n",
                            static_cast<unsigned>(stats.camera_id),
                            camera_list.cameras.front().name.c_str());
            }
            return true;
        }
        if (camera_step == CameraStep::WaitResult) {
            if (!drain_camera()) {
                return false;
            }
            if (camera_step == CameraStep::WaitResult &&
                std::chrono::steady_clock::now() - camera_step_started >
                    std::chrono::milliseconds(8000)) {
                stats.camera_error = "the host did not answer the camera start";
                return false;
            }
            return true;
        }
        if (camera_step == CameraStep::Frames || camera_step == CameraStep::Stop) {
            // The transport already ended the stream after a stop request, so
            // nothing else is expected here.
            if (!receive_camera()) {
                return false;
            }
            if (camera_step != CameraStep::Done &&
                std::chrono::steady_clock::now() - camera_step_started >
                    std::chrono::milliseconds(5000)) {
                stats.camera_error =
                    camera_step == CameraStep::Stop
                        ? "the host did not finish the camera stream after the stop"
                        : "the camera produced " + std::to_string(stats.camera_frames) +
                              " frames in 5 s";
                return false;
            }
            return true;
        }
        return true;
    };

    // ---- viewer relay probe (verify --port-forward-local) ----
    // The viewer starts the same 127.0.0.1 listener a GUI session uses, then
    // connects to it like an ordinary local application. This covers the
    // listener, one CPFW connection per accepted socket and the pump loop, not
    // just the raw session calls the probe above exercises.
    stats.port_forward_local_probe = options.port_forward_local;
    std::unique_ptr<chast::PortForwardClient> local_forward;
    enum class LocalForwardStep { Connect, Send, Drain, Done };
    LocalForwardStep local_forward_step = LocalForwardStep::Connect;
    std::vector<uint8_t> local_forward_payload;
    std::vector<uint8_t> local_forward_received;
    size_t local_forward_sent = 0;
    SOCKET local_forward_socket = INVALID_SOCKET;
    std::array<char, 64 * 1024> local_forward_buffer{};
    if (stats.port_forward_local_probe) {
        if (!info.port_forward_enabled) {
            return fail("the server did not announce port forwarding "
                        "(serve --allow-port-forward)");
        }
        if (options.forward_host.empty() || options.forward_port == 0) {
            return fail("the local port-forward probe has no target");
        }
        local_forward = std::make_unique<chast::PortForwardClient>(*session);
        uint16_t bound = 0;
        const chast::Error started = local_forward->start(
            1, options.forward_host, options.forward_port, 0, &bound);
        if (!started.ok()) {
            return fail("start_port_forward: " + started.to_string());
        }
        stats.forward_local_port = bound;
        if (!options.quiet) {
            std::printf("quic: port forward listening on 127.0.0.1:%u -> %s:%u\n",
                        static_cast<unsigned>(bound), options.forward_host.c_str(),
                        static_cast<unsigned>(options.forward_port));
        }
        local_forward_payload = file_probe_content(kPortForwardProbeBytes);
        local_forward_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (local_forward_socket == INVALID_SOCKET) {
            return fail("cannot create the local port-forward client");
        }
        u_long nonblocking = 1;
        ioctlsocket(local_forward_socket, FIONBIO, &nonblocking);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(bound);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::connect(local_forward_socket, reinterpret_cast<const sockaddr*>(&address),
                  sizeof(address));
    }
    auto advance_port_forward_local = [&]() -> bool {
        if (!stats.port_forward_local_probe ||
            local_forward_step == LocalForwardStep::Done) {
            return true;
        }
        if (local_forward) {
            for (const std::string& event : local_forward->pump()) {
                if (!options.quiet) {
                    std::printf("quic: %s\n", event.c_str());
                }
            }
            if (!local_forward->error().empty()) {
                stats.forward_local_error = local_forward->error();
                return false;
            }
        }
        if (local_forward_step == LocalForwardStep::Connect) {
            fd_set writable;
            FD_ZERO(&writable);
            FD_SET(local_forward_socket, &writable);
            timeval immediate{0, 0};
            const int ready = select(0, nullptr, &writable, nullptr, &immediate);
            if (ready == SOCKET_ERROR) {
                stats.forward_local_error = "the local forward client select failed";
                return false;
            }
            if (ready == 0) {
                return true;
            }
            int so_error = 0;
            int length = sizeof(so_error);
            if (getsockopt(local_forward_socket, SOL_SOCKET, SO_ERROR,
                           reinterpret_cast<char*>(&so_error), &length) != 0 ||
                so_error != 0) {
                stats.forward_local_error =
                    "cannot connect to the local forward listener";
                return false;
            }
            local_forward_step = LocalForwardStep::Send;
        }
        if (local_forward_step == LocalForwardStep::Send) {
            while (local_forward_sent < local_forward_payload.size()) {
                const size_t remaining =
                    local_forward_payload.size() - local_forward_sent;
                const int chunk = static_cast<int>(
                    remaining > chast::kMaxPortForwardChunkBytes
                        ? chast::kMaxPortForwardChunkBytes
                        : remaining);
                const int sent = ::send(
                    local_forward_socket,
                    reinterpret_cast<const char*>(local_forward_payload.data() +
                                                  local_forward_sent),
                    chunk, 0);
                if (sent > 0) {
                    local_forward_sent += static_cast<size_t>(sent);
                    continue;
                }
                if (sent == SOCKET_ERROR && socket_would_block()) {
                    return true;
                }
                stats.forward_local_error =
                    "the local forward client could not push the payload";
                return false;
            }
            shutdown(local_forward_socket, SD_SEND);
            local_forward_step = LocalForwardStep::Drain;
        }
        if (local_forward_step == LocalForwardStep::Drain) {
            for (int i = 0; i < 16; ++i) {
                const int got = ::recv(local_forward_socket,
                                       local_forward_buffer.data(),
                                       static_cast<int>(local_forward_buffer.size()), 0);
                if (got > 0) {
                    local_forward_received.insert(local_forward_received.end(),
                                                  local_forward_buffer.data(),
                                                  local_forward_buffer.data() + got);
                    stats.forward_local_bytes = local_forward_received.size();
                    continue;
                }
                if (got == 0) {
                    if (local_forward_received != local_forward_payload) {
                        stats.forward_local_error =
                            "the relayed bytes do not match the payload (" +
                            std::to_string(local_forward_received.size()) + " of " +
                            std::to_string(local_forward_payload.size()) + " bytes)";
                        return false;
                    }
                    stats.forward_local_ok = true;
                    closesocket(local_forward_socket);
                    local_forward_socket = INVALID_SOCKET;
                    local_forward->stop();
                    local_forward.reset();
                    local_forward_step = LocalForwardStep::Done;
                    if (!options.quiet) {
                        std::printf("quic: the local listener relayed %llu bytes "
                                    "through the host\n",
                                    static_cast<unsigned long long>(
                                        local_forward_received.size()));
                    }
                    return true;
                }
                if (socket_would_block()) {
                    return true;
                }
                stats.forward_local_error =
                    "the local forward client lost the connection";
                return false;
            }
        }
        return true;
    };

    std::unique_ptr<chast::IAudioDecoder> audio_decoder;
    std::mutex audio_decoder_mutex;
    auto ensure_audio_decoder = [&](const chast::AudioInfo& audio) -> bool {
        std::lock_guard<std::mutex> lock(audio_decoder_mutex);
        if (!options.audio || !audio.enabled) {
            return true;
        }
        if (audio_decoder && audio_decoder->sample_rate() == audio.sample_rate &&
            audio_decoder->channels() == audio.channels) {
            return true;
        }
        audio_decoder.reset();
        std::string audio_error;
        audio_decoder = chast::create_audio_decoder(audio, &audio_error);
        if (!audio_decoder) {
            stats.error = "audio decoder creation failed: " + audio_error;
            return false;
        }
        return true;
    };
    if (options.audio) {
        if (!info.audio.enabled) {
            return fail("the server did not announce audio (serve with --audio)");
        }
        if (!ensure_audio_decoder(info.audio)) {
            return fail(stats.error);
        }
    }
    if (options.microphone && !info.microphone_enabled) {
        return fail("the server did not grant the microphone (serve with --microphone)");
    }
    std::unique_ptr<chast::IAudioPlayer> audio_player;
    if (options.play) {
        chast::AudioPlayerConfig player_config;
        player_config.collect_timing_events = options.audio_playout_trace;
        player_config.late_tolerance_ms = options.audio_late_tolerance_ms;
        player_config.render_buffer_ms = options.audio_render_buffer_ms;
        if (options.audio_capture_anchor) {
            // Sender-time scheduling: capture stamps plus a fixed lead, with
            // the host clock offset arriving from the first latency reply.
            player_config.arrival_anchored = false;
            player_config.lead_ms = options.audio_lead_ms;
        } else {
            // The viewer GUI plays system audio on arrival; mirror that here
            // so the CLI measurement exercises the same path.
            player_config.arrival_anchored = true;
            player_config.arrival_phase_correction =
                options.audio_arrival_phase_correction;
            player_config.lead_ms = 0;
            player_config.late_tolerance_ms = options.audio_late_tolerance_ms;
            player_config.anchor_gather_blocks = 6;
        }
        if (options.audio_keep_late_blocks) {
            // About 49 days: effectively no deadline rejection during a probe,
            // while retaining the player's normal queue and recovery policies.
            player_config.late_tolerance_ms = UINT32_MAX;
            std::printf("receiver: experimental late-block retention enabled "
                        "(queue limit and stall re-anchoring remain active)\n");
        }
        player_config.preserve_queue_on_reanchor =
            options.audio_preserve_reanchor_queue;
        if (options.audio_preserve_reanchor_queue) {
            std::printf("receiver: experimental re-anchor queue preservation enabled\n");
        }
        player_config.adaptive_jitter = options.adaptive_jitter;
        player_config.adaptive_jitter_config.max_lead_ms = options.audio_jitter_max_ms;
        player_config.adaptive_jitter_config.raise_step_max_ms = options.audio_jitter_step_ms;
        player_config.adaptive_jitter_config.window_ms = options.audio_jitter_window_ms;
        player_config.clock_drift_correction = options.audio_drift_correction;
        std::string player_error;
        audio_player = chast::create_audio_player(player_config, &player_error);
        if (!audio_player) {
            return fail("audio player creation failed: " + player_error);
        }
        if (chast::Error started = audio_player->start(); !started.ok()) {
            return fail("audio player start failed: " + started.to_string());
        }
        audio_player->set_mute(options.mute_playback);
    }

    chast::DecoderConfig decoder_config;
    decoder_config.codec = info.codec;
    decoder_config.chroma = info.chroma;
    std::unique_ptr<chast::IVideoDecoder> decoder =
        chast::create_decoder(decoder_config, &error);
    if (!decoder) {
        return fail("decoder creation failed: " + error);
    }
    stats.decoder = decoder->implementation();

    // VP9 has no Annex B delimiter, so verify's offline replay cannot re-split
    // the saved file; it replays the access units exactly as they arrived.
    const bool keep_replay_units =
        options.mode == "verify" && info.codec == chast::VideoCodec::Vp9;

    FILE* sink = nullptr;
    if (!options.save.empty() &&
        (fopen_s(&sink, options.save.c_str(), "wb") != 0 || !sink)) {
        return fail("could not open " + options.save);
    }
    // The handshake names the codec so the recorder can refuse an unsupported one
// up front; the MP4 sample description itself follows each encoded picture, and
// a mid-session size change rolls the recording into a new segment.
    chast_tools::Mp4Recorder recorder;
    if (!options.record.empty()) {
        // The host's consent is advisory on the wire, so every viewer honours
        // it locally; this CLI is a viewer too.
        if (!info.record_enabled) {
            return fail("recording: the host did not grant recording consent");
        }
        std::string record_error;
        if (!recorder.open(options.record, info.codec, info.width, info.height, &record_error)) {
            return fail("recording: " + record_error);
        }
    }

    const auto start = std::chrono::steady_clock::now();
    size_t next_access_ticket_renewal = 0;
    auto access_ticket_renewal_at = start + std::chrono::seconds(20);
    // A finite window bounds a stalled peer. The extra 20 s covers the
    // sender's own duration and the closing Stats/Bye exchange, so the normal
    // end is always the server's FIN, not this deadline.
    const double window = options.seconds > 0.0 ? options.seconds + 20.0 : 0.0;
    const auto deadline =
        window > 0.0
            ? start + std::chrono::milliseconds(static_cast<long long>(window * 1000.0))
            : (std::chrono::steady_clock::time_point::max)();
    auto last_frame = start;
    auto last_keyframe_request = start - std::chrono::seconds(10);
    auto next_keyframe_request =
        start + std::chrono::milliseconds(options.keyframe_request_ms);
    uint64_t expected_seq = 0;
    std::vector<chast::DecodedFrame> frames;
    bool saw_video_end = false;
    auto last_probe = start - std::chrono::seconds(1);
    bool clock_synced = false;
    int64_t clock_offset_us = 0;

    // verify covers the mid-session switch: one request for the output that is
    // already streaming (the host answers Ok without rebuilding), then one past
    // the end of the announced list (NotFound). They are spaced wider than the
    // host's 1 s switch rate limit.
    if (options.mode == "verify" && options.display_switch && !info.displays.empty()) {
        if (options.merged) {
            // Asking for the merge that is already running must be a no-op.
            stats.switch_ok_index = chast::kDisplayAll;
        } else {
            size_t target = options.display_set ? options.display : 0;
            if (target >= info.displays.size()) {
                target = 0;
            }
            stats.switch_ok_index = static_cast<uint16_t>(target);
        }
        const size_t past = info.displays.size() + 2;
        if (past < chast::kMaxDisplayCount) {
            stats.switch_bad_index = static_cast<uint16_t>(past);
        }
    }
    bool switch_ok_sent = false;
    bool switch_bad_sent = false;
    auto switch_bad_at = start + std::chrono::milliseconds(2400);

    // StreamInfo and the pictures travel on different QUIC streams, so the
    // first picture at a new size can arrive before its announcement. Track
    // what the decoder was built for instead of what was last announced: a
    // frame header that got here first can rebuild it, and the announcement
    // that follows then finds it already current.
    chast::VideoCodec decoder_codec = info.codec;
    chast::VideoChroma decoder_chroma = info.chroma;
    uint32_t decoder_width = info.width;
    uint32_t decoder_height = info.height;
    auto rebuild_decoder = [&](chast::VideoCodec codec, chast::VideoChroma chroma,
                               uint32_t width, uint32_t height) -> bool {
        if (decoder_codec == codec && decoder_chroma == chroma &&
            decoder_width == width && decoder_height == height) {
            return true;
        }
        decoder.reset();
        chast::DecoderConfig updated_decoder;
        updated_decoder.codec = codec;
        updated_decoder.chroma = chroma;
        decoder = chast::create_decoder(updated_decoder, &error);
        if (!decoder) {
            stats.error = "decoder recreation failed: " + error;
            return false;
        }
        stats.decoder = decoder->implementation();
        decoder_codec = codec;
        decoder_chroma = chroma;
        decoder_width = width;
        decoder_height = height;
        last_keyframe_request = start - std::chrono::seconds(10);
        return true;
    };

    // Applies every queued StreamInfo. Returns false with stats.error set when
    // a replacement decoder cannot be created.
    auto drain_stream_updates = [&]() -> bool {
        chast::ServerInfo update;
        while (session->take_stream_update(update)) {
            ++stats.stream_updates;
            const bool reconfigure = update.codec != decoder_codec ||
                                     update.chroma != decoder_chroma ||
                                     update.width != decoder_width ||
                                     update.height != decoder_height;
            info = update;
            stats.last_update = update;
            stats.codec = info.codec;
            stats.chroma = info.chroma;
            stats.width = info.width;
            stats.height = info.height;
            stats.source_width = info.source_width;
            stats.source_height = info.source_height;
            stats.origin_x = info.origin_x;
            stats.origin_y = info.origin_y;
            stats.displays = info.displays;
            stats.input_enabled = info.input_enabled;
            stats.clipboard_enabled = info.clipboard_enabled;
            stats.target_bitrate = info.bitrate;
            stats.framerate = info.framerate;
            if (!stats.lowest_target_bitrate || info.bitrate < stats.lowest_target_bitrate) {
                stats.lowest_target_bitrate = info.bitrate;
                stats.recovered_target_bitrate = 0;
            } else if (info.bitrate > stats.lowest_target_bitrate) {
                stats.recovered_target_bitrate =
                    (std::max)(stats.recovered_target_bitrate, info.bitrate);
            }
            stats.audio_info = info.audio;
            stats.audio_announced = info.audio.enabled;
            stats.audio_datagram = info.audio_datagram;
            if (!ensure_audio_decoder(info.audio)) {
                return false;
            }
            if (reconfigure &&
                !rebuild_decoder(info.codec, info.chroma, info.width, info.height)) {
                return false;
            }
            if (!options.quiet) {
                std::printf("quic: stream description updated: %s%s %ux%u from %ux%u at %d,%d\n",
                            chast_tools::codec_name(info.codec),
                            info.chroma == chast::VideoChroma::Yuv444 ? " 4:4:4" : " 4:2:0",
                            info.width, info.height,
                            info.source_width, info.source_height, info.origin_x,
                            info.origin_y);
            }
        }
        return true;
    };

    auto drain_permission_updates = [&] {
        chast::PermissionMask permission_mask = 0;
        while (session->take_permission_update(permission_mask)) {
            stats.permissions = permission_mask;
            ++stats.permission_updates;
            if (!options.quiet) {
                std::printf("quic: host permissions updated to 0x%08X\n", permission_mask);
            }
        }
    };

    // A real-host permission narrowing is only useful if the viewer actually
    // stops offering the revoked feature. Ask once before the update so the
    // real host has answered through the browse channel, then require the
    // same request to fail with PermissionDenied after the update arrives.
    bool file_list_before_sent = false;
    bool file_list_before_answered = false;
    bool file_list_after_checked = false;
    uint32_t file_list_before_id = 0;
    uint32_t file_list_after_id = 0;
    auto advance_file_list_probe = [&]() -> bool {
        if (!options.file_list_probe) {
            return true;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!file_list_before_sent && now - start >= std::chrono::seconds(2)) {
            file_list_before_id = 0x0AC1E001u;
            const chast::Error asked = session->request_file_list(file_list_before_id, "");
            if (!asked.ok()) {
                stats.error = "file list before narrowing: " + asked.to_string();
                return false;
            }
            file_list_before_sent = true;
            if (!options.quiet) {
                std::printf("quic: file list request sent before permission narrowing\n");
            }
        }
        if (file_list_before_sent && !file_list_before_answered) {
            chast::FileListResult result;
            while (session->take_file_list_result(result)) {
                if (result.request_id != file_list_before_id) {
                    continue;
                }
                file_list_before_answered = true;
                if (!options.quiet) {
                    std::printf("quic: file list before narrowing answered code=%u reason=%s\n",
                                static_cast<unsigned>(result.code), result.reason.c_str());
                }
                break;
            }
        }
        if (file_list_before_answered && stats.permission_updates > 0 &&
            !file_list_after_checked) {
            file_list_after_id = 0x0AC1E002u;
            const chast::Error denied =
                session->request_file_list(file_list_after_id, "");
            if (denied.status() != chast::Status::PermissionDenied) {
                stats.error = "file list after narrowing was not denied: " +
                              denied.to_string();
                return false;
            }
            file_list_after_checked = true;
            if (!options.quiet) {
                std::printf("quic: file list after narrowing denied: %s\n",
                            denied.to_string().c_str());
            }
        }
        return true;
    };

    auto drain_clipboard = [&] {
        chast::ClipboardContent content;
        while (session->take_clipboard_content(content)) {
            ++stats.clipboard_received;
            const std::string text = content.text();
            stats.clipboard_contents.push_back(content);
            if (!options.quiet) {
                std::printf("clipboard: rich formats=%zu text=%s\n", content.formats.size(),
                            text.c_str());
            }
        }
        chast::ClipboardUpdate update;
        while (session->take_clipboard_update(update)) {
            ++stats.clipboard_received;
            if (!options.quiet) {
                std::printf("clipboard: seq=%llu text=%s\n",
                            static_cast<unsigned long long>(update.seq), update.text.c_str());
            }
        }
    };

    // Only the newest pointer state matters, so take_cursor_update() replaces
    // anything not yet read instead of queueing it.
    auto drain_cursor = [&] {
        chast::CursorUpdate update;
        while (session->take_cursor_update(update)) {
            ++stats.cursor_updates;
            if (!update.sprite.empty()) {
                ++stats.cursor_shapes;
            }
            stats.cursor_visible = update.visible;
            stats.cursor_x = update.x;
            stats.cursor_y = update.y;
        }
    };

    auto drain_desktop_state = [&] {
        chast::DesktopKind kind = chast::DesktopKind::Default;
        while (session->take_desktop_state(kind)) {
            ++stats.desktop_states;
            stats.desktop_kind = kind;
        }
    };

    auto drain_privacy_state = [&] {
        bool enabled = false;
        chast::PrivacyModeCode code = chast::PrivacyModeCode::Ok;
        std::string reason;
        while (session->take_privacy_mode_state(enabled, code, reason)) {
            ++stats.privacy_updates;
            stats.privacy_last_enabled = enabled;
            stats.privacy_last_code = code;
            stats.privacy_last_reason = reason;
            if (enabled && code == chast::PrivacyModeCode::Ok) {
                stats.privacy_on_seen = true;
            } else if (!enabled && code == chast::PrivacyModeCode::Ok) {
                stats.privacy_off_seen = true;
            }
            if (!options.quiet) {
                std::printf("quic: privacy mode %s: code %u%s%s\n",
                            enabled ? "on" : "off", static_cast<unsigned>(code),
                            reason.empty() ? "" : ": ", reason.c_str());
            }
        }
    };

    auto drain_sas_result = [&] {
        chast::SasCode code = chast::SasCode::Ok;
        std::string reason;
        while (session->take_sas_result(code, reason)) {
            ++stats.sas_updates;
            stats.sas_last_code = code;
            stats.sas_last_reason = reason;
            if (code == chast::SasCode::Ok) {
                stats.sas_ok_seen = true;
            }
            if (!options.quiet) {
                std::printf("quic: SAS result: code %u%s%s\n",
                            static_cast<unsigned>(code), reason.empty() ? "" : ": ",
                            reason.c_str());
            }
        }
    };

    auto drain_chat = [&] {
        std::string text;
        while (session->take_chat(text)) {
            ++stats.chat_received;
            stats.chat_texts.push_back(text);
            if (!options.quiet) {
                std::printf("quic: chat from host (%zu bytes): %s\n", text.size(),
                            text.c_str());
            }
        }
    };

    auto drain_display_switch_results = [&] {
        uint16_t index = 0;
        chast::DisplaySwitchCode code = chast::DisplaySwitchCode::Ok;
        std::string reason;
        while (session->take_display_switch_result(index, code, reason)) {
            ++stats.display_switch_results;
            stats.last_switch_index = index;
            stats.last_switch_code = code;
            stats.last_switch_reason = reason;
            if (code == chast::DisplaySwitchCode::Ok) {
                ++stats.display_switch_ok;
                if (index == stats.switch_ok_index) {
                    // The host starts its cooldown when it handles the request,
                    // which can lag sending while an encoder is rebuilding.
                    switch_bad_at = std::chrono::steady_clock::now() +
                                    std::chrono::milliseconds(1200);
                }
            } else {
                ++stats.display_switch_refused;
            }
            if (!options.quiet) {
                std::printf("quic: display switch %u: %s%s%s\n", index,
                            code == chast::DisplaySwitchCode::Ok ? "accepted" : "refused",
                            reason.empty() ? "" : ": ", reason.c_str());
            }
        }
    };

    // verify --display-mode drives four requests in order, spaced past the
    // host's one-second rate limit: a no-op for the running mode (Ok without a
    // StreamInfo), a real change, the restore of the original, and a mode the
    // output does not report (refused). Every answer echoes the request, so
    // the probe also proves the channel correlates them.
    enum class ModeStep {
        WaitList,
        SendNoop,
        WaitNoop,
        SendChange,
        WaitChange,
        WaitChangeUpdate,
        SendRestore,
        WaitRestore,
        WaitRestoreUpdate,
        SendRefused,
        WaitRefused,
        SendLeave,
        WaitLeave,
        WaitLeaveUpdate,
        Done,
    };
    stats.mode_probe = options.mode == "verify" && options.display_mode;
    if (stats.mode_probe) {
        stats.mode_display = static_cast<uint16_t>(options.display);
        for (size_t i = 0; i < info.displays.size(); ++i) {
            const chast::DisplayDescription& display = info.displays[i];
            if (display.left == info.origin_x && display.top == info.origin_y &&
                static_cast<uint32_t>(display.right - display.left) == info.source_width &&
                static_cast<uint32_t>(display.bottom - display.top) == info.source_height) {
                stats.mode_display = static_cast<uint16_t>(i);
                break;
            }
        }
    }
    ModeStep mode_step = ModeStep::WaitList;
    auto mode_next_send = start + std::chrono::milliseconds(3200);
    auto mode_update_deadline = mode_next_send;
    bool mode_list_sent = false;
    uint16_t mode_expected_width = 0;
    uint16_t mode_expected_height = 0;
    uint16_t mode_expected_refresh = 0;
    uint64_t mode_updates_before_change = 0;
    uint64_t mode_updates_before_restore = 0;
    uint64_t mode_updates_before_leave = 0;
    auto mode_name = [](uint16_t width, uint16_t height, uint16_t refresh) {
        return std::to_string(width) + "x" + std::to_string(height) + " at " +
               std::to_string(refresh) + " Hz";
    };
    auto advance_mode_probe = [&]() -> bool {
        if (!stats.mode_probe) {
            return true;
        }
        const auto now = std::chrono::steady_clock::now();
        chast::DisplayModeList list;
        while (session->take_display_modes(list)) {
            ++stats.mode_lists;
            stats.modes = list.modes;
            stats.modes_code = list.code;
            stats.modes_error = list.reason;
            if (!options.quiet) {
                std::printf("quic: display modes for %u: %zu listed%s%s\n", list.display,
                            list.modes.size(), list.reason.empty() ? "" : ", ",
                            list.reason.c_str());
            }
            if (list.display != stats.mode_display) {
                stats.error =
                    "the mode list described display " + std::to_string(list.display) +
                    ", not " + std::to_string(stats.mode_display);
                return false;
            }
            if (mode_step != ModeStep::WaitList) {
                continue;
            }
            if (list.code != chast::DisplayModeCode::Ok || list.modes.empty()) {
                stats.error = "the host could not list the display modes" +
                              (list.reason.empty() ? std::string() : ": " + list.reason);
                return false;
            }
            const chast::DisplayModeInfo* original = nullptr;
            for (const chast::DisplayModeInfo& mode : list.modes) {
                if (mode.current) {
                    original = &mode;
                    break;
                }
            }
            if (original == nullptr) {
                stats.error = "the mode list did not mark the running mode";
                return false;
            }
            stats.mode_original_width = original->width;
            stats.mode_original_height = original->height;
            stats.mode_original_refresh = original->refresh_hz;
            // Prefer another pixel size with the same refresh; a refresh-only
            // mode is the fallback when sizes do not vary.
            const chast::DisplayModeInfo* target = nullptr;
            for (const chast::DisplayModeInfo& mode : list.modes) {
                if ((mode.width != original->width || mode.height != original->height) &&
                    mode.refresh_hz == original->refresh_hz) {
                    target = &mode;
                    break;
                }
            }
            if (target == nullptr) {
                for (const chast::DisplayModeInfo& mode : list.modes) {
                    if (mode.width != original->width || mode.height != original->height) {
                        target = &mode;
                        break;
                    }
                }
            }
            if (target == nullptr) {
                for (const chast::DisplayModeInfo& mode : list.modes) {
                    if (mode.refresh_hz != original->refresh_hz &&
                        mode.width == original->width && mode.height == original->height) {
                        target = &mode;
                        break;
                    }
                }
            }
            if (target == nullptr) {
                stats.error = "the display reports no other mode to switch to";
                return false;
            }
            stats.mode_target_width = target->width;
            stats.mode_target_height = target->height;
            stats.mode_target_refresh = target->refresh_hz;
            // A mode outside the enumerated list must be refused.
            stats.mode_bad_width = 9999;
            stats.mode_bad_height = 9999;
            stats.mode_bad_refresh = 60;
            stats.mode_plan_ready = true;
            if (!options.quiet) {
                std::printf("quic: display mode probe: %s -> %s\n",
                            mode_name(stats.mode_original_width, stats.mode_original_height,
                                      stats.mode_original_refresh).c_str(),
                            mode_name(stats.mode_target_width, stats.mode_target_height,
                                      stats.mode_target_refresh).c_str());
            }
            mode_step = ModeStep::SendNoop;
            mode_next_send = now;
        }

        uint16_t answered_index = 0;
        uint16_t answered_width = 0;
        uint16_t answered_height = 0;
        uint16_t answered_refresh = 0;
        chast::DisplayModeCode code = chast::DisplayModeCode::Ok;
        std::string reason;
        while (session->take_display_mode_result(answered_index, answered_width,
                                                 answered_height, answered_refresh, code,
                                                 reason)) {
            ++stats.mode_results;
            stats.last_mode_index = answered_index;
            stats.last_mode_width = answered_width;
            stats.last_mode_height = answered_height;
            stats.last_mode_refresh = answered_refresh;
            stats.last_mode_code = code;
            stats.last_mode_reason = reason;
            if (code == chast::DisplayModeCode::Ok) {
                ++stats.mode_ok;
            } else {
                ++stats.mode_refused;
            }
            if (!options.quiet) {
                std::printf("quic: display mode %ux%u at %u Hz: %s%s%s\n", answered_width,
                            answered_height, answered_refresh,
                            code == chast::DisplayModeCode::Ok ? "accepted" : "refused",
                            reason.empty() ? "" : ": ", reason.c_str());
            }
            if (answered_index != stats.mode_display ||
                answered_width != mode_expected_width ||
                answered_height != mode_expected_height ||
                answered_refresh != mode_expected_refresh) {
                stats.error = "the display mode answer did not echo the request";
                return false;
            }
            switch (mode_step) {
                case ModeStep::WaitNoop:
                    if (code != chast::DisplayModeCode::Ok) {
                        stats.error = "the request for the running mode was refused: " + reason;
                        return false;
                    }
                    mode_step = ModeStep::SendChange;
                    mode_next_send = now + std::chrono::milliseconds(1200);
                    break;
                case ModeStep::WaitChange:
                    if (code != chast::DisplayModeCode::Ok) {
                        stats.error = "the display mode change was refused: " + reason;
                        return false;
                    }
                    mode_update_deadline = now + std::chrono::seconds(2);
                    mode_step = ModeStep::WaitChangeUpdate;
                    break;
                case ModeStep::WaitRestore:
                    if (code != chast::DisplayModeCode::Ok) {
                        stats.error = "restoring the original display mode was refused: " + reason;
                        return false;
                    }
                    mode_update_deadline = now + std::chrono::seconds(2);
                    mode_step = ModeStep::WaitRestoreUpdate;
                    break;
                case ModeStep::WaitRefused:
                    if (code == chast::DisplayModeCode::Ok) {
                        stats.error =
                            "the host accepted a mode the display does not report";
                        return false;
                    }
                    stats.refused_mode_echoed = true;
                    stats.refused_mode_index = answered_index;
                    stats.refused_mode_width = answered_width;
                    stats.refused_mode_height = answered_height;
                    stats.refused_mode_refresh = answered_refresh;
                    stats.refused_mode_reason = reason;
                    // Leave the output changed so the host's end-of-session
                    // guard is the one that puts the original back.
                    mode_step = ModeStep::SendLeave;
                    mode_next_send = now + std::chrono::milliseconds(1200);
                    break;
                case ModeStep::WaitLeave:
                    if (code != chast::DisplayModeCode::Ok) {
                        stats.error = "leaving the display in the new mode was refused: " +
                                      reason;
                        return false;
                    }
                    mode_update_deadline = now + std::chrono::seconds(2);
                    mode_step = ModeStep::WaitLeaveUpdate;
                    break;
                default:
                    stats.error = "an unexpected display mode answer arrived";
                    return false;
            }
        }

        if (mode_step == ModeStep::WaitChangeUpdate) {
            // A StreamInfo may already have been taken while the frame that
            // announced the new size was being decoded, so compare counters
            // instead of waiting for another one to arrive.
            if (stats.stream_updates > mode_updates_before_change) {
                stats.mode_change_update_seen = true;
                stats.mode_change_source_width = stats.source_width;
                stats.mode_change_source_height = stats.source_height;
                mode_step = ModeStep::SendRestore;
                mode_next_send = now + std::chrono::milliseconds(1200);
            } else if (now >= mode_update_deadline) {
                stats.error = "the host never announced the changed source size";
                return false;
            }
        } else if (mode_step == ModeStep::WaitRestoreUpdate) {
            if (stats.stream_updates > mode_updates_before_restore) {
                stats.mode_restore_update_seen = true;
                stats.mode_restore_source_width = stats.source_width;
                stats.mode_restore_source_height = stats.source_height;
                mode_step = ModeStep::SendRefused;
                mode_next_send = now + std::chrono::milliseconds(1200);
            } else if (now >= mode_update_deadline) {
                stats.error = "the host never announced the restored source size";
                return false;
            }
        } else if (mode_step == ModeStep::WaitLeaveUpdate) {
            if (stats.stream_updates > mode_updates_before_leave) {
                stats.mode_leave_update_seen = true;
                stats.mode_leave_source_width = stats.source_width;
                stats.mode_leave_source_height = stats.source_height;
                mode_step = ModeStep::Done;
            } else if (now >= mode_update_deadline) {
                stats.error = "the host never announced the source size it left behind";
                return false;
            }
        }

        if (mode_step == ModeStep::WaitList) {
            if (!mode_list_sent && now >= mode_next_send) {
                mode_list_sent = true;
                if (chast::Error asked = session->request_display_modes(stats.mode_display);
                    !asked.ok()) {
                    stats.error = "request_display_modes: " + asked.to_string();
                    return false;
                }
                if (!options.quiet) {
                    std::printf("quic: asking display %u for its modes\n",
                                stats.mode_display);
                }
            }
            return true;
        }
        if (mode_step == ModeStep::Done || now < mode_next_send) {
            return true;
        }
        switch (mode_step) {
            case ModeStep::SendNoop:
                mode_expected_width = stats.mode_original_width;
                mode_expected_height = stats.mode_original_height;
                mode_expected_refresh = stats.mode_original_refresh;
                mode_step = ModeStep::WaitNoop;
                break;
            case ModeStep::SendChange:
                mode_expected_width = stats.mode_target_width;
                mode_expected_height = stats.mode_target_height;
                mode_expected_refresh = stats.mode_target_refresh;
                mode_updates_before_change = stats.stream_updates;
                mode_step = ModeStep::WaitChange;
                break;
            case ModeStep::SendRestore:
                mode_expected_width = stats.mode_original_width;
                mode_expected_height = stats.mode_original_height;
                mode_expected_refresh = stats.mode_original_refresh;
                mode_updates_before_restore = stats.stream_updates;
                mode_step = ModeStep::WaitRestore;
                break;
            case ModeStep::SendRefused:
                mode_expected_width = stats.mode_bad_width;
                mode_expected_height = stats.mode_bad_height;
                mode_expected_refresh = stats.mode_bad_refresh;
                mode_step = ModeStep::WaitRefused;
                break;
            case ModeStep::SendLeave:
                mode_expected_width = stats.mode_target_width;
                mode_expected_height = stats.mode_target_height;
                mode_expected_refresh = stats.mode_target_refresh;
                mode_updates_before_leave = stats.stream_updates;
                mode_step = ModeStep::WaitLeave;
                break;
            default:
                return true;
        }
        if (chast::Error sent_mode = session->request_set_display_mode(
                stats.mode_display, mode_expected_width, mode_expected_height,
                mode_expected_refresh);
            !sent_mode.ok()) {
            stats.error = "request_set_display_mode: " + sent_mode.to_string();
            return false;
        }
        return true;
    };

    // The first call may wait for the audio FIN that follows the video's; all
    // later calls take whatever is already queued.
    chast::AudioHeader audio_header;
    std::vector<uint8_t> audio_payload;
    chast::AudioPacketReorderBuffer audio_reorder(
        std::chrono::milliseconds(options.audio_reorder_wait_ms));
    std::atomic<bool> audio_finished{false};
    std::atomic<uint64_t> audio_poll_gap_max_us{0};
    std::atomic<uint64_t> audio_decode_push_max_us{0};
    auto last_audio_poll = std::chrono::steady_clock::time_point{};
    auto count_audio = [&](const std::vector<chast::DecodedAudio>& blocks) {
        for (const chast::DecodedAudio& block : blocks) {
            const size_t channels = block.channels == 0 ? 1 : block.channels;
            stats.audio_samples += block.samples.size() / channels;
            for (int16_t sample : block.samples) {
                stats.audio_energy += static_cast<double>(sample) * sample;
            }
            stats.audio_energy_values += block.samples.size();
        }
    };
    // Test-only clock skew for the drift A/B: changing the capture stamps
    // simulates a host clock drifting against the viewer, while the clock
    // offset from LatencyReply stays the true one. The skew follows the
    // block's capture time relative to the first played block, so setup and
    // decode delays cannot leak into the synthetic drift.
    uint64_t drift_first_capture_ms = 0;
    auto play_audio = [&](const std::vector<chast::DecodedAudio>& blocks) {
        if (!audio_player) {
            return;
        }
        for (const chast::DecodedAudio& block : blocks) {
            chast::DecodedAudio adjusted;
            const chast::DecodedAudio* pushed_block = &block;
            if (options.audio_drift_ppm != 0 && block.capture_ms != 0) {
                if (drift_first_capture_ms == 0) {
                    drift_first_capture_ms = block.capture_ms;
                }
                const int64_t elapsed_ms =
                    static_cast<int64_t>(block.capture_ms) -
                    static_cast<int64_t>(drift_first_capture_ms);
                const int64_t skew =
                    elapsed_ms * static_cast<int64_t>(options.audio_drift_ppm) / 1000000;
                adjusted = block;
                const int64_t capture = static_cast<int64_t>(block.capture_ms) + skew;
                adjusted.capture_ms = capture > 0 ? static_cast<uint64_t>(capture) : 0;
                pushed_block = &adjusted;
            }
            if (chast::Error pushed = audio_player->push(*pushed_block); !pushed.ok()) {
                if (stats.audio_player_error.empty()) {
                    stats.audio_player_error = pushed.to_string();
                }
                return;
            }
        }
    };
    auto process_audio_packet = [&](chast::AudioPacket& packet,
                                    uint64_t missing_sequences) {
        std::lock_guard<std::mutex> decoder_lock(audio_decoder_mutex);
        const chast::AudioHeader& header = packet.header;
        const std::vector<uint8_t>& payload = packet.payload;
        if (missing_sequences > 0) {
            ++stats.audio_gaps;
            stats.audio_missing += missing_sequences;
            if (audio_decoder) {
                const uint32_t fill = static_cast<uint32_t>(
                    (std::min<uint64_t>)(missing_sequences, 5));
                for (uint32_t back = fill; back > 0; --back) {
                    std::vector<chast::DecodedAudio> concealed_blocks;
                    chast::Error concealed = audio_decoder->conceal(header, back,
                                                                      concealed_blocks);
                    if (!concealed.ok()) {
                        break;
                    }
                    for (chast::DecodedAudio& block : concealed_blocks) {
                        block.diagnostic_sequence = header.seq - back;
                        block.diagnostic_received_steady_us = packet.received_steady_us;
                        block.diagnostic_reordered_steady_us = packet.reordered_steady_us;
                        block.diagnostic_revealed_by_sequence = header.seq;
                        block.diagnostic_concealed = true;
                    }
                    if (!concealed_blocks.empty()) {
                        ++stats.audio_concealed;
                        count_audio(concealed_blocks);
                        play_audio(concealed_blocks);
                    }
                }
            }
        }
        if (!audio_decoder) {
            return;
        }
        if (header.payload_size != payload.size() ||
            chast::crc32(payload.data(), payload.size()) != header.payload_crc32) {
            ++stats.audio_crc_errors;
            return;
        }
        const auto decode_started = std::chrono::steady_clock::now();
        std::vector<chast::DecodedAudio> blocks;
        chast::Error decoded_audio = audio_decoder->decode(
            header, payload.data(), payload.size(), blocks);
        if (!decoded_audio.ok()) {
            ++stats.audio_decode_errors;
            if (stats.audio_decode_errors == 1) {
                std::fprintf(stderr, "audio decode: %s\n",
                             decoded_audio.to_string().c_str());
            }
            return;
        }
        for (chast::DecodedAudio& block : blocks) {
            block.diagnostic_sequence = header.seq;
            block.diagnostic_received_steady_us = packet.received_steady_us;
            block.diagnostic_reordered_steady_us = packet.reordered_steady_us;
        }
        count_audio(blocks);
        play_audio(blocks);
        const auto decode_push_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - decode_started).count();
        audio_decode_push_max_us.store((std::max)(
            audio_decode_push_max_us.load(),
            static_cast<uint64_t>((std::max)(int64_t{0}, decode_push_us))));
    };
    auto drain_audio = [&](std::chrono::milliseconds wait) {
        if (!options.audio) {
            return;
        }
        const auto poll_started = std::chrono::steady_clock::now();
        if (last_audio_poll != std::chrono::steady_clock::time_point{}) {
            const auto gap = std::chrono::duration_cast<std::chrono::microseconds>(
                poll_started - last_audio_poll).count();
            audio_poll_gap_max_us.store((std::max)(
                audio_poll_gap_max_us.load(),
                static_cast<uint64_t>((std::max)(int64_t{0}, gap))));
        }
        last_audio_poll = poll_started;
        // PLC sounds continuously stretched past a few frames; cap the fill
        // at 100 ms and let a longer outage stay silent.
        for (;;) {
            uint64_t received_steady_us = 0;
            chast::Error next = session->receive_audio(
                audio_header, audio_payload, wait, &received_steady_us);
            wait = std::chrono::milliseconds(0);
            if (next.status() == chast::Status::WaitTimeout) {
                break;
            }
            if (next.status() == chast::Status::Unavailable) {
                audio_finished.store(session->audio_finished());
                break;
            }
            if (!next.ok()) {
                ++stats.audio_protocol_errors;
                if (stats.audio_protocol_errors == 1) {
                    std::fprintf(stderr, "audio receive: %s\n", next.to_string().c_str());
                }
                break;
            }
            ++stats.audio_received;
            stats.audio_bytes += audio_payload.size();
            const bool reordered = audio_reorder.has_later_pending(audio_header.seq);
            chast::AudioPacket packet;
            packet.header = audio_header;
            packet.payload = std::move(audio_payload);
            packet.received_steady_us = received_steady_us;
            if (!audio_reorder.push(std::move(packet))) {
                ++stats.audio_reordered;
                continue;
            }
            if (reordered) {
                ++stats.audio_reordered;
            }
            chast::AudioPacket ready;
            uint64_t missing_sequences = 0;
            while (audio_reorder.pop_ready(
                chast::AudioPacketReorderBuffer::Clock::now(), ready,
                missing_sequences)) {
                if (options.audio_playout_trace) {
                    ready.reordered_steady_us =
                        static_cast<uint64_t>(steady_clock_us());
                }
                process_audio_packet(ready, missing_sequences);
            }
        }
        chast::AudioPacket ready;
        uint64_t missing_sequences = 0;
        while (audio_reorder.pop_ready(
            chast::AudioPacketReorderBuffer::Clock::now(), ready,
                missing_sequences, audio_finished.load())) {
            if (options.audio_playout_trace) {
                ready.reordered_steady_us =
                    static_cast<uint64_t>(steady_clock_us());
            }
            process_audio_packet(ready, missing_sequences);
        }
    };

    // ---- microphone uplink probe (verify --microphone) ----
    // The synthetic source stands in for a WASAPI capture endpoint: mono Opus
    // at 48 kHz. Opening the stream is the switch; closing it must end the
    // host's CMIC stream without touching video or system sound.
    std::unique_ptr<chast::IMicrophoneCapture> microphone_capture;
    if (options.microphone) {
        std::string microphone_error;
        microphone_capture = make_synthetic_microphone_capture(&microphone_error);
        if (!microphone_capture) {
            return fail("synthetic microphone: " + microphone_error);
        }
        stats.microphone_info = microphone_capture->info();
        if (stats.microphone_info.codec != chast::AudioCodec::Opus ||
            stats.microphone_info.sample_rate != 48000 ||
            stats.microphone_info.channels != 1 ||
            stats.microphone_info.frame_samples != chast::kOpusFrameSamples) {
            return fail("the synthetic microphone format is not 48 kHz mono Opus");
        }
    }
    auto drain_microphone = [&] {
        if (!microphone_capture) {
            return;
        }
        chast::EncodedAudio packet;
        while (microphone_capture->take_packet(packet)) {
            chast::AudioHeader header;
            header.codec = stats.microphone_info.codec;
            header.sample_rate = stats.microphone_info.sample_rate;
            header.channels = stats.microphone_info.channels;
            header.frame_samples = stats.microphone_info.frame_samples;
            header.pts_ms = packet.capture_ms;
            header.capture_ms = packet.capture_ms;
            chast::Error sent = session->send_microphone(
                header, packet.data.data(), packet.data.size());
            if (sent.ok()) {
                ++stats.microphone_packets;
                stats.microphone_bytes += packet.data.size();
            } else if (sent.status() == chast::Status::WaitTimeout) {
                ++stats.microphone_dropped;
            } else {
                ++stats.microphone_send_errors;
                if (stats.microphone_send_errors == 1) {
                    std::fprintf(stderr, "send_microphone: %s\n",
                                 sent.to_string().c_str());
                }
            }
        }
        if (microphone_capture->failed()) {
            ++stats.microphone_send_errors;
            stats.error = "microphone capture: " + microphone_capture->error();
        }
    };
    const auto microphone_start_at = start + std::chrono::milliseconds(800);
    const auto microphone_stop_at = start + std::chrono::milliseconds(2500);
    auto stop_microphone_probe = [&] {
        if (!microphone_capture || !stats.microphone_started || stats.microphone_stopped) {
            return;
        }
        drain_microphone();
        session->stop_microphone();
        microphone_capture->stop();
        stats.microphone_dropped += microphone_capture->stats().dropped;
        stats.microphone_stopped = true;
        if (!options.quiet) {
            std::printf("quic: microphone stream closed after %llu packets\n",
                        static_cast<unsigned long long>(stats.microphone_packets));
        }
    };

    // Privacy mode: turn the host's overlay on, hold it long enough to keep
    // decoding frames under it, then turn it off. The answers arrive on the
    // control stream; only the host knows whether the overlay is real.
    stats.privacy_probe = options.mode == "verify" && options.privacy;
    bool privacy_on_sent = false;
    bool privacy_off_sent = false;
    const auto privacy_on_at = start + std::chrono::milliseconds(800);
    const auto privacy_off_at = start + std::chrono::milliseconds(2600);
    // SAS: ask once the stream is live and let the host's answer come back on
    // the control stream. The loopback host answers through its test callback.
    stats.sas_probe = options.mode == "verify" && options.sas;
    bool sas_sent = false;
    const auto sas_at = start + std::chrono::milliseconds(1200);
    // Chat: the host's greeting was queued at the stream announcement; send
    // the reply once the stream is live and drain whatever arrived each pass.
    stats.chat_probe = options.chat_probe != nullptr;
    bool chat_sent = false;
    bool text_input_sent = false;
    const auto chat_at = start + std::chrono::milliseconds(1500);

    // Stream preferences: request the encoder already running, change the
    // quality and frame ceiling, restore them, then change the quality alone
    // (the coded sequence must survive it without an IDR on H.264), restore
    // it, and ask for the other encoder family. Each step waits for its answer
    // and, when the change was applied, for the StreamInfo announcing the new
    // picture, so the host is never sent a request it has not caught up with.
    stats.stream_options_probe = options.mode == "verify" && options.stream_options;
    enum class StreamOptionStep {
        WaitStart,
        WaitSameCodec,
        WaitChange,
        WaitChangeUpdate,
        WaitRestore,
        WaitRestoreUpdate,
        WaitRestoreSettle,
        WaitRateOnly,
        WaitRateOnlyUpdate,
        WaitRateOnlyCheck,
        WaitRateOnlyRestore,
        WaitRateOnlyRestoreUpdate,
        WaitAlt,
        WaitAltUpdate,
        WaitAltRestore,
        WaitAltRestoreAnswer,
        WaitAltRestoreUpdate,
        Done,
    };
    StreamOptionStep stream_step = StreamOptionStep::WaitStart;
    const uint16_t probe_fps = 15;
    // The host encodes at this rate until a viewer caps it; zero in the tool
    // means the encoder's own default, which is what the host would report.
    const uint16_t host_fps =
        static_cast<uint16_t>(options.framerate == 0 ? 30 : options.framerate);
    const uint16_t capped_fps = (std::min)(host_fps, probe_fps);
    const chast::VideoCodec stream_base_codec = info.codec;
    // The other family is only a comparison vote. H.264 and HEVC need a
    // matching vendor runtime, so the host may report it unsupported; the
    // checks below accept that outcome and verify the working codec stays.
    const chast::VideoCodec stream_alt_codec = stream_base_codec == chast::VideoCodec::H264
                                                   ? chast::VideoCodec::Hevc
                                                   : chast::VideoCodec::H264;
    stats.stream_option_base_codec = stream_base_codec;
    auto stream_next_send = start + std::chrono::milliseconds(3200);
    uint64_t stream_updates_before = 0;
    // Let the IDR the preceding step forced land before sampling the keyframe
    // count for the rate-only step; frames and time keep a slow host from
    // being sampled too early.
    uint64_t stream_settle_frames = 0;
    auto stream_settle_at = start;
    uint64_t stream_rate_frames = 0;
    auto stream_rate_check_at = start;
    uint64_t stream_rate_keyframes_before = 0;
    auto stream_preference = [](chast::VideoCodec codec) {
        switch (codec) {
            case chast::VideoCodec::H264:
                return chast::StreamCodecPreference::H264;
            case chast::VideoCodec::Hevc:
                return chast::StreamCodecPreference::Hevc;
            case chast::VideoCodec::Av1:
                return chast::StreamCodecPreference::Av1;
            case chast::VideoCodec::Vp9:
                return chast::StreamCodecPreference::Vp9;
        }
        return chast::StreamCodecPreference::Auto;
    };
    auto send_stream_options = [&](chast::StreamCodecPreference codec, uint16_t max_fps,
                                   chast::StreamQuality quality,
                                   chast::VideoChroma chroma) -> bool {
        chast::StreamOptions request;
        request.codec = codec;
        request.max_fps = max_fps;
        request.quality = quality;
        request.chroma = chroma;
        if (chast::Error sent = session->request_stream_options(request); !sent.ok()) {
            stats.error = "request_stream_options: " + sent.to_string();
            return false;
        }
        stream_updates_before = stats.stream_updates;
        return true;
    };
    auto stream_answer_matches = [&](const chast::StreamOptionsResult& result,
                                     chast::VideoCodec codec, uint16_t fps,
                                     chast::StreamQuality quality) {
        // The base family is expected to keep the session's chroma preference;
        // the alternative family is requested as 4:2:0 because only VP9 has a
        // 4:4:4 encoder.
        const chast::VideoChroma chroma =
            codec == stream_base_codec ? options.chroma : chast::VideoChroma::Yuv420;
        return result.codec == codec && result.fps == fps && result.quality == quality &&
               result.chroma == chroma;
    };
    auto stream_answer_detail = [](const chast::StreamOptionsResult& result) {
        std::string detail = std::string(chast_tools::codec_name(result.codec)) +
                             (result.chroma == chast::VideoChroma::Yuv444 ? " 4:4:4" : " 4:2:0") +
                             " at " + std::to_string(result.fps) + " fps, quality " +
                             std::to_string(static_cast<unsigned>(result.quality));
        if (!result.reason.empty()) {
            detail += ": " + result.reason;
        }
        return detail;
    };
    auto advance_stream_options = [&]() -> bool {
        if (!stats.stream_options_probe || stream_step == StreamOptionStep::Done) {
            return true;
        }
        const auto now = std::chrono::steady_clock::now();
        chast::StreamOptionsResult result;
        while (session->take_stream_options_result(result)) {
            ++stats.stream_option_results;
            stats.stream_option_last_code = result.code;
            stats.stream_option_last_codec = result.codec;
            stats.stream_option_last_fps = result.fps;
            stats.stream_option_last_quality = result.quality;
            stats.stream_option_last_reason = result.reason;
            if (!options.quiet) {
                std::printf("quic: stream options: %s\n", stream_answer_detail(result).c_str());
            }
            if (result.code != chast::StreamOptionsCode::Ok && result.reason.empty()) {
                stats.error = "a stream-option refusal carried no reason";
                return false;
            }
            switch (stream_step) {
                case StreamOptionStep::WaitSameCodec:
                    if (result.code != chast::StreamOptionsCode::Ok) {
                        stats.error =
                            "the request for the running encoder was refused: " + result.reason;
                        return false;
                    }
                    if (!stream_answer_matches(result, stream_base_codec, host_fps,
                                               chast::StreamQuality::High)) {
                        stats.error =
                            "the request for the running encoder was answered with " +
                            stream_answer_detail(result);
                        return false;
                    }
                    if (!send_stream_options(stream_preference(stream_base_codec), probe_fps,
                                             chast::StreamQuality::Balanced, options.chroma)) {
                        return false;
                    }
                    stream_step = StreamOptionStep::WaitChange;
                    break;
                case StreamOptionStep::WaitChange:
                    if (result.code != chast::StreamOptionsCode::Ok) {
                        stats.error =
                            "the quality/frame-rate change was refused: " + result.reason;
                        return false;
                    }
                    if (!stream_answer_matches(result, stream_base_codec, capped_fps,
                                               chast::StreamQuality::Balanced)) {
                        stats.error = "the quality/frame-rate change was answered with " +
                                      stream_answer_detail(result);
                        return false;
                    }
                    stats.stream_option_change_fps = result.fps;
                    stats.stream_option_change_quality = result.quality;
                    stream_step = StreamOptionStep::WaitChangeUpdate;
                    break;
                case StreamOptionStep::WaitRestore:
                    if (result.code != chast::StreamOptionsCode::Ok) {
                        stats.error = "restoring the quality and frame rate was refused: " +
                                      result.reason;
                        return false;
                    }
                    if (!stream_answer_matches(result, stream_base_codec, host_fps,
                                               chast::StreamQuality::High)) {
                        stats.error = "restoring the quality and frame rate was answered with " +
                                      stream_answer_detail(result);
                        return false;
                    }
                    stream_step = StreamOptionStep::WaitRestoreUpdate;
                    break;
                case StreamOptionStep::WaitRateOnly:
                    if (result.code != chast::StreamOptionsCode::Ok) {
                        stats.error =
                            "the quality-only change was refused: " + result.reason;
                        return false;
                    }
                    if (!stream_answer_matches(result, stream_base_codec, host_fps,
                                               chast::StreamQuality::Balanced)) {
                        stats.error = "the quality-only change was answered with " +
                                      stream_answer_detail(result);
                        return false;
                    }
                    stream_step = StreamOptionStep::WaitRateOnlyUpdate;
                    break;
                case StreamOptionStep::WaitRateOnlyRestore:
                    if (result.code != chast::StreamOptionsCode::Ok) {
                        stats.error = "restoring the quality alone was refused: " + result.reason;
                        return false;
                    }
                    if (!stream_answer_matches(result, stream_base_codec, host_fps,
                                               chast::StreamQuality::High)) {
                        stats.error = "restoring the quality alone was answered with " +
                                      stream_answer_detail(result);
                        return false;
                    }
                    stream_step = StreamOptionStep::WaitRateOnlyRestoreUpdate;
                    break;
                case StreamOptionStep::WaitAlt:
                    stats.stream_option_alt_seen = true;
                    if (result.code == chast::StreamOptionsCode::Ok && result.codec == stream_base_codec) {
                        stats.stream_option_alt_unsupported = true;
                        stats.stream_option_alt_reason = "preference retained; family is not usable by every active display and viewer";
                        stream_step = StreamOptionStep::Done;
                        break;
                    }
                    if (result.code == chast::StreamOptionsCode::Ok) {
                        if (!stream_answer_matches(result, stream_alt_codec, host_fps,
                                                   chast::StreamQuality::High)) {
                            stats.error = "the other encoder family was answered with " +
                                          stream_answer_detail(result);
                            return false;
                        }
                        stats.stream_option_alt_ok = true;
                        stats.stream_option_alt_codec = result.codec;
                        stream_step = StreamOptionStep::WaitAltUpdate;
                    } else if (result.code == chast::StreamOptionsCode::Unsupported) {
                        if (result.codec != stream_base_codec) {
                            stats.error = "the Unsupported answer described " +
                                          stream_answer_detail(result);
                            return false;
                        }
                        stats.stream_option_alt_unsupported = true;
                        stats.stream_option_alt_reason = result.reason;
                        stream_step = StreamOptionStep::Done;
                    } else {
                        stats.error = "the request for the other encoder family failed: " +
                                      stream_answer_detail(result);
                        return false;
                    }
                    break;
                case StreamOptionStep::WaitAltRestoreAnswer:
                    if (result.code != chast::StreamOptionsCode::Ok) {
                        stats.error = "restoring the original encoder was refused: " +
                                      result.reason;
                        return false;
                    }
                    if (!stream_answer_matches(result, stream_base_codec, host_fps,
                                               chast::StreamQuality::High)) {
                        stats.error = "restoring the original encoder was answered with " +
                                      stream_answer_detail(result);
                        return false;
                    }
                    stream_step = StreamOptionStep::WaitAltRestoreUpdate;
                    break;
                case StreamOptionStep::WaitStart:
                case StreamOptionStep::WaitChangeUpdate:
                case StreamOptionStep::WaitRestoreUpdate:
                case StreamOptionStep::WaitRestoreSettle:
                case StreamOptionStep::WaitRateOnlyUpdate:
                case StreamOptionStep::WaitRateOnlyCheck:
                case StreamOptionStep::WaitRateOnlyRestoreUpdate:
                case StreamOptionStep::WaitAltUpdate:
                case StreamOptionStep::WaitAltRestore:
                case StreamOptionStep::WaitAltRestoreUpdate:
                case StreamOptionStep::Done:
                    // These steps wait on a StreamInfo or on the pacing timer,
                    // not on an answer.
                    break;
            }
        }
        if (stream_step == StreamOptionStep::WaitStart && now >= stream_next_send) {
            if (!send_stream_options(stream_preference(stream_base_codec), 0,
                                     chast::StreamQuality::High, options.chroma)) {
                return false;
            }
            stream_step = StreamOptionStep::WaitSameCodec;
        } else if (stream_step == StreamOptionStep::WaitChangeUpdate &&
                   stats.stream_updates > stream_updates_before) {
            stats.stream_option_change_update_fps = stats.last_update.framerate;
            if (stats.last_update.codec != stream_base_codec ||
                stats.last_update.framerate != capped_fps) {
                stats.error = std::string("the quality/frame-rate change announced ") +
                              chast_tools::codec_name(stats.last_update.codec) + " at " +
                              std::to_string(stats.last_update.framerate) + " fps";
                return false;
            }
            stats.stream_option_change_update_seen = true;
            if (!send_stream_options(stream_preference(stream_base_codec), 0,
                                     chast::StreamQuality::High, options.chroma)) {
                return false;
            }
            stream_step = StreamOptionStep::WaitRestore;
        } else if (stream_step == StreamOptionStep::WaitRestoreUpdate &&
                   stats.stream_updates > stream_updates_before) {
            stats.stream_option_restore_update_fps = stats.last_update.framerate;
            if (stats.last_update.codec != stream_base_codec ||
                stats.last_update.framerate != host_fps) {
                stats.error = std::string("the restored stream was announced as ") +
                              chast_tools::codec_name(stats.last_update.codec) + " at " +
                              std::to_string(stats.last_update.framerate) + " fps";
                return false;
            }
            stats.stream_option_restore_update_seen = true;
            stats.stream_option_restore_update_bitrate = stats.last_update.bitrate;
            // The restore forced an IDR (the frame rate changed). Let it land
            // before the keyframe baseline, so only pictures caused by the
            // rate-only request can move the count afterwards.
            stream_settle_frames = stats.received + 8;
            stream_settle_at = now + std::chrono::milliseconds(350);
            stream_step = StreamOptionStep::WaitRestoreSettle;
        } else if (stream_step == StreamOptionStep::WaitRestoreSettle &&
                   now >= stream_settle_at && stats.received >= stream_settle_frames) {
            stream_rate_keyframes_before = stats.keyframes;
            if (!send_stream_options(stream_preference(stream_base_codec), 0,
                                     chast::StreamQuality::Balanced, options.chroma)) {
                return false;
            }
            stream_step = StreamOptionStep::WaitRateOnly;
        } else if (stream_step == StreamOptionStep::WaitRateOnlyUpdate &&
                   stats.stream_updates > stream_updates_before) {
            if (stats.last_update.codec != stream_base_codec ||
                stats.last_update.framerate != host_fps) {
                stats.error = std::string("the quality-only change re-announced ") +
                              chast_tools::codec_name(stats.last_update.codec) + " at " +
                              std::to_string(stats.last_update.framerate) + " fps";
                return false;
            }
            if (stats.last_update.bitrate >= stats.stream_option_restore_update_bitrate) {
                stats.error = "the Balanced quality step did not lower the announced bitrate";
                return false;
            }
            stats.stream_option_rate_update_seen = true;
            stats.stream_option_rate_update_bitrate = stats.last_update.bitrate;
            stats.stream_option_rate_encoder = stats.last_update.encoder;
            stream_rate_frames = stats.received + 8;
            stream_rate_check_at = now + std::chrono::milliseconds(400);
            stream_step = StreamOptionStep::WaitRateOnlyCheck;
        } else if (stream_step == StreamOptionStep::WaitRateOnlyCheck &&
                   now >= stream_rate_check_at && stats.received >= stream_rate_frames) {
            stats.stream_option_rate_keyframes =
                stats.keyframes - stream_rate_keyframes_before;
            if (!send_stream_options(stream_preference(stream_base_codec), 0,
                                     chast::StreamQuality::High, options.chroma)) {
                return false;
            }
            stream_step = StreamOptionStep::WaitRateOnlyRestore;
        } else if (stream_step == StreamOptionStep::WaitRateOnlyRestoreUpdate &&
                   stats.stream_updates > stream_updates_before) {
            if (stats.last_update.codec != stream_base_codec ||
                stats.last_update.framerate != host_fps ||
                stats.last_update.bitrate <= stats.stream_option_rate_update_bitrate) {
                stats.error = std::string("restoring the quality alone was announced as ") +
                              chast_tools::codec_name(stats.last_update.codec) + " at " +
                              std::to_string(stats.last_update.framerate) + " fps, " +
                              std::to_string(stats.last_update.bitrate / 1000u) + " kbps";
                return false;
            }
            if (!send_stream_options(stream_preference(stream_alt_codec), 0,
                                     chast::StreamQuality::High,
                                     chast::VideoChroma::Yuv420)) {
                return false;
            }
            stream_step = StreamOptionStep::WaitAlt;
        } else if (stream_step == StreamOptionStep::WaitAltUpdate &&
                   stats.stream_updates > stream_updates_before) {
            if (stats.last_update.codec != stream_alt_codec) {
                stats.error = std::string("the other encoder family was announced as ") +
                              chast_tools::codec_name(stats.last_update.codec);
                return false;
            }
            // Let a few pictures of the alternative codec reach the decoder
            // before restoring the original vote.
            stream_next_send = now + std::chrono::milliseconds(1200);
            stream_step = StreamOptionStep::WaitAltRestore;
        } else if (stream_step == StreamOptionStep::WaitAltRestore &&
                   now >= stream_next_send) {
            if (!send_stream_options(stream_preference(stream_base_codec), 0,
                                     chast::StreamQuality::High, options.chroma)) {
                return false;
            }
            stream_step = StreamOptionStep::WaitAltRestoreAnswer;
        } else if (stream_step == StreamOptionStep::WaitAltRestoreUpdate &&
                   stats.stream_updates > stream_updates_before) {
            if (stats.last_update.codec != stream_base_codec) {
                stats.error = std::string("the restored encoder was announced as ") +
                              chast_tools::codec_name(stats.last_update.codec);
                return false;
            }
            stats.stream_option_codec_restored = true;
            stream_step = StreamOptionStep::Done;
        }
        return true;
    };

    std::jthread audio_thread;
    audio_worker = &audio_thread;
    if (options.audio) {
        audio_thread = std::jthread([&](std::stop_token stop_token) {
            while (!stop_token.stop_requested() && !audio_finished.load()) {
                drain_audio(std::chrono::milliseconds(10));
            }
        });
    }

    while (std::chrono::steady_clock::now() < deadline) {
        if (next_access_ticket_renewal < options.access_ticket_renewals.size() &&
            std::chrono::steady_clock::now() >= access_ticket_renewal_at) {
            const chast::Error renewed = session->renew_access_ticket(
                options.access_ticket_renewals[next_access_ticket_renewal],
                std::chrono::seconds(10));
            if (!renewed.ok()) {
                return fail("renew_access_ticket: " + renewed.to_string());
            }
            ++next_access_ticket_renewal;
            access_ticket_renewal_at += std::chrono::seconds(20);
            if (!options.quiet) {
                std::printf("quic: access ticket renewed (%zu/%zu)\n",
                            next_access_ticket_renewal,
                            options.access_ticket_renewals.size());
            }
        }
        // The mode probe's answers arrive on the control stream, so take them
        // before waiting on video: a host that is rebuilding capture sends no
        // frames while a mode change is applied.
        if (!advance_mode_probe()) {
            return fail(stats.error);
        }
        if (!drain_stream_updates()) {
            return fail(stats.error);
        }
        drain_permission_updates();
        if (!advance_file_list_probe()) {
            return fail(stats.error);
        }
        if (stats.clipboard_over_limit_sent && !stats.clipboard_followup_sent &&
            std::chrono::steady_clock::now() >= clipboard_followup_at) {
            chast::ClipboardContent followup =
                rich_clipboard_probe(kClipboardAfterOverflow);
            if (chast::Error sent = session->send_clipboard_content(std::move(followup));
                !sent.ok()) {
                ++stats.clipboard_errors;
                if (stats.clipboard_errors == 1) {
                    std::fprintf(stderr, "send_clipboard_content: %s\n",
                                 sent.to_string().c_str());
                }
            } else {
                ++stats.clipboard_sent;
                stats.clipboard_followup_sent = true;
            }
        }
        drain_clipboard();
        if (!advance_file_upload()) {
            return fail(stats.error);
        }
        if (!advance_file_download()) {
            return fail(stats.download_error.empty() ? stats.error : stats.download_error);
        }
        if (!advance_file_browse()) {
            return fail(stats.browse_error.empty() ? stats.error : stats.browse_error);
        }
        if (!advance_port_forward()) {
            return fail(stats.forward_error.empty() ? stats.error : stats.forward_error);
        }
        if (!advance_port_forward_local()) {
            return fail(stats.forward_local_error.empty() ? stats.error
                                                          : stats.forward_local_error);
        }
        if (!advance_terminal()) {
            return fail(stats.terminal_error.empty() ? stats.error : stats.terminal_error);
        }
        if (!advance_camera()) {
            return fail(stats.camera_error.empty() ? stats.error : stats.camera_error);
        }
        drain_cursor();
        drain_desktop_state();
        drain_privacy_state();
        drain_sas_result();
        drain_chat();
        if (!advance_stream_options()) {
            return fail(stats.error);
        }
        drain_display_switch_results();
        drain_permission_updates();
        if (!advance_file_list_probe()) {
            return fail(stats.error);
        }
        if (options.microphone && !stats.microphone_started &&
            std::chrono::steady_clock::now() >= microphone_start_at) {
            if (chast::Error started = session->start_microphone(stats.microphone_info);
                !started.ok()) {
                return fail("start_microphone: " + started.to_string());
            }
            stats.microphone_started = true;
            microphone_capture->start();
        }
        if (options.microphone && stats.microphone_started &&
            std::chrono::steady_clock::now() >= microphone_stop_at) {
            stop_microphone_probe();
        }
        if (stats.privacy_probe) {
            const auto now = std::chrono::steady_clock::now();
            if (!privacy_on_sent && now >= privacy_on_at) {
                stats.privacy_luma_before =
                    stats.decoded > 0 ? stats.last_frame_luma : -1.0;
                if (chast::Error sent = session->set_privacy_mode(true); !sent.ok()) {
                    return fail("set_privacy_mode: " + sent.to_string());
                }
                privacy_on_sent = true;
            } else if (privacy_on_sent && !privacy_off_sent && stats.privacy_on_seen &&
                       now >= privacy_off_at) {
                if (chast::Error sent = session->set_privacy_mode(false); !sent.ok()) {
                    return fail("set_privacy_mode: " + sent.to_string());
                }
                privacy_off_sent = true;
            }
        }
        if (stats.sas_probe && !sas_sent && std::chrono::steady_clock::now() >= sas_at) {
            if (chast::Error requested = session->request_sas(); !requested.ok()) {
                return fail("request_sas: " + requested.to_string());
            }
            sas_sent = true;
        }
        if (stats.chat_probe && !chat_sent &&
            std::chrono::steady_clock::now() >= chat_at) {
            chat_sent = true;
            if (chast::Error sent = session->send_chat(kViewerChatLine); !sent.ok()) {
                ++stats.chat_errors;
                std::fprintf(stderr, "send_chat: %s\n", sent.to_string().c_str());
            } else {
                ++stats.chat_sent;
            }
        }
        if (stats.chat_probe && stats.input_enabled && !text_input_sent &&
            std::chrono::steady_clock::now() >= chat_at) {
            text_input_sent = true;
            if (chast::Error sent = session->send_text_input(kViewerTextLine);
                !sent.ok()) {
                ++stats.text_errors;
                std::fprintf(stderr, "send_text_input: %s\n",
                             sent.to_string().c_str());
            } else {
                ++stats.text_sent;
            }
        }
        drain_microphone();
        {
            const auto probe_now = std::chrono::steady_clock::now();
            if (probe_now - last_probe >= std::chrono::seconds(1)) {
                last_probe = probe_now;
                if (audio_player && options.audio_playout_trace) {
                    const auto played = audio_player->stats();
                    const auto queued = session->audio_receive_stats();
                    const double latency = clock_synced ? chast::audio_playout_latency_ms(
                        played.playout_capture_ms, played.playout_scheduled_ms, clock_offset_us) : -1;
                    const double target = clock_synced ? chast::audio_playout_latency_ms(
                        played.playout_capture_ms, played.playout_target_ms, clock_offset_us) : -1;
                    std::printf("audio-trace: t=%.1f played=%llu starved=%llu device-starved=%llu "
                                "device-max-gap=%llu late-accepted=%llu late-drop=%llu overflow=%llu stale-rx=%llu buffer=%u endpoint-buffer=%u jit=%u "
                                "latency=%.1f target=%.1f frame-age=%.1f rx-peak=%zu rx-max=%.1f "
                                "arrival-max-gap=%.1f arrival-gaps-over-100ms=%llu "
                                "audio-poll-max=%.1f audio-decode-push-max=%.1f video-decode-max=%.1f ms\n",
                                std::chrono::duration<double>(probe_now - start).count(),
                                static_cast<unsigned long long>(played.played_frames),
                                static_cast<unsigned long long>(played.starved_ms),
                                static_cast<unsigned long long>(played.device_starved_ms),
                                static_cast<unsigned long long>(played.device_max_gap_ms),
                                static_cast<unsigned long long>(played.tolerated_late_blocks),
                                static_cast<unsigned long long>(played.late_drops),
                                static_cast<unsigned long long>(played.overflow_drops),
                                static_cast<unsigned long long>(queued.stale_drops),
                                played.buffer_ms, played.endpoint_buffer_ms,
                                played.jitter_ms, latency, target,
                                stats.last_frame_age_ms, queued.peak_queued,
                                static_cast<double>(queued.max_residence_us) / 1000.0,
                                static_cast<double>(queued.max_arrival_gap_us) / 1000.0,
                                static_cast<unsigned long long>(queued.arrival_gaps_over_100ms),
                                 static_cast<double>(audio_poll_gap_max_us.load()) / 1000.0,
                                 static_cast<double>(audio_decode_push_max_us.load()) / 1000.0,
                                static_cast<double>(stats.video_decode_max_us) / 1000.0);
                }
                ++stats.probes_sent;
                if (chast::Error probed = session->send_latency_probe(); !probed.ok()) {
                    ++stats.probe_errors;
                    if (stats.probe_errors == 1) {
                        std::fprintf(stderr, "latency probe: %s\n",
                                     probed.to_string().c_str());
                    }
                } else {
                    stats.latency = session->latency();
                    if (stats.latency.valid) {
                        clock_synced = true;
                        clock_offset_us = stats.latency.offset_us;
                        if (audio_player) {
                            audio_player->set_clock_offset(stats.latency.offset_us / 1000);
                        }
                    }
                }
            }
        }
        chast::FrameHeader header;
        std::vector<uint8_t> payload;
        // Control slots keep only the newest message, so a long wait on video
        // can swallow an announcement that a later one replaces. Wake often
        // enough that each StreamInfo and switch answer is taken on its own.
        // Audio does not wake receive_frame, and the GUI polls at 10 ms while
        // it is active; mirror that or the CLI skew would include a whole
        // video wait the GUI does not pay.
        const std::chrono::milliseconds receive_wait =
            (options.audio || options.microphone) ? std::chrono::milliseconds(10)
                                                  : std::chrono::milliseconds(250);
        chast::Error received = session->receive_frame(header, payload, receive_wait);
        // Drain audio right after every wait so it never queues behind a stall.
        drain_microphone();
        drain_privacy_state();
        drain_sas_result();
        drain_chat();
        if (!advance_stream_options()) {
            return fail(stats.error);
        }
        drain_display_switch_results();
        // Wall-clock scheduling: a rebuild after the accepted switch can starve
        // frames, and a frame-driven timer would then never send the refusal.
        {
            const auto now = std::chrono::steady_clock::now();
            if (!switch_ok_sent && stats.switch_ok_index != chast::kDisplayAuto &&
                stats.received > 0 && now - start >= std::chrono::milliseconds(1200)) {
                switch_ok_sent = true;
                if (chast::Error sent_switch =
                        session->request_display_switch(stats.switch_ok_index);
                    !sent_switch.ok()) {
                    return fail("request_display_switch: " + sent_switch.to_string());
                }
                // Receiving the answer starts the refusal's cooldown timer.
            }
            if (!switch_bad_sent && stats.display_switch_ok > 0 &&
                stats.switch_bad_index != chast::kDisplayAuto &&
                now >= switch_bad_at) {
                switch_bad_sent = true;
                if (chast::Error sent_switch =
                        session->request_display_switch(stats.switch_bad_index);
                    !sent_switch.ok()) {
                    return fail("request_display_switch: " + sent_switch.to_string());
                }
            }
        }
        if (received.status() == chast::Status::WaitTimeout) {
            if (session->async_error().ok() && !session->video_finished() &&
                std::chrono::steady_clock::now() - last_frame < std::chrono::seconds(30)) {
                continue;
            }
            saw_video_end = session->video_finished();
            if (!saw_video_end) {
                const chast::Error async = session->async_error();
                stats.error = async.ok() ? "no frames arrived for 30 s" : async.to_string();
            }
            break;
        }
        if (received.status() == chast::Status::Unavailable) {
            saw_video_end = session->video_finished();
            if (!saw_video_end) {
                const chast::Error async = session->async_error();
                stats.error = async.ok() ? "the connection closed before the video stream "
                                           "ended"
                                         : async.to_string();
            }
            break;
        }
        if (!received.ok()) {
            return fail("receive: " + received.to_string());
        }

        ++stats.received;
        last_frame = std::chrono::steady_clock::now();
        // Tracked for every key frame, not only the clock-synced ones, so the
        // diagnostic beside the worst frame age cannot understate the IDR.
        if (header.keyframe && payload.size() > stats.max_keyframe_bytes)
            stats.max_keyframe_bytes = payload.size();
        if (header.idr) {
            if (stats.idr_arrivals.size() >= 128) {
                stats.idr_arrivals.erase(stats.idr_arrivals.begin());
            }
            stats.idr_arrivals.push_back({
                header.seq, payload.size(), static_cast<uint64_t>(steady_clock_us())});
        }

        if (header.capture_ms == 0) {
            ++stats.frames_without_capture;
        } else if (clock_synced) {
            const int64_t age_us = steady_clock_us() + clock_offset_us -
                                   static_cast<int64_t>(header.capture_ms) * 1000;
            // A wild value means the offset does not belong to this clock pair
            // (or the frame is a replay); do not fold it into the reported age.
            if (age_us > -100000 && age_us < 10000000) {
                stats.last_frame_age_ms =
                    static_cast<double>(std::max<int64_t>(age_us, 0)) / 1000.0;
                stats.max_frame_age_ms =
                    (std::max)(stats.max_frame_age_ms, stats.last_frame_age_ms);
                if (!options.quiet && stats.last_frame_age_ms > 1000.0) {
                    const double elapsed = std::chrono::duration<double>(
                                               std::chrono::steady_clock::now() - start)
                                               .count();
                    std::fprintf(stderr,
                                 "frame age: %.0f ms at seq %llu (%ux%u) t=%.1f s\n",
                                 stats.last_frame_age_ms,
                                 static_cast<unsigned long long>(header.seq), header.width,
                                 header.height, elapsed);
                }
            }
        }

        if (options.keyframe_request_ms > 0 &&
            last_frame >= next_keyframe_request) {
            session->request_keyframe();
            next_keyframe_request = last_frame +
                std::chrono::milliseconds(options.keyframe_request_ms);
        }
        if (header.seq != expected_seq) {
            ++stats.gaps;
            if (stats.gaps == 1 && !options.quiet) {
                std::fprintf(stderr, "sequence gap: expected %llu, got %llu\n",
                             static_cast<unsigned long long>(expected_seq),
                             static_cast<unsigned long long>(header.seq));
            }
        }
        expected_seq = header.seq + 1;

        if (header.codec != info.codec || header.chroma != info.chroma ||
            header.width != info.width || header.height != info.height) {
            // Look for the announcement that belongs to this picture before
            // treating the disagreement as a violation.
            if (!drain_stream_updates()) {
                return fail(stats.error);
            }
        }
        if (header.codec != info.codec || header.chroma != info.chroma ||
            header.width != info.width || header.height != info.height) {
            // The announcement still lost the race. The frame header names the
            // new stream precisely, so rebuild for it and decode this unit; the
            // StreamInfo that follows will find the decoder current.
            if (!rebuild_decoder(header.codec, header.chroma, header.width, header.height)) {
                return fail(stats.error);
            }
            if (!options.quiet) {
                std::printf("quic: stream is %s%s %ux%u before its announcement\n",
                            chast_tools::codec_name(header.codec),
                            header.chroma == chast::VideoChroma::Yuv444 ? " 4:4:4" : " 4:2:0",
                            header.width, header.height);
            }
        }
        if (chast::crc32(payload.data(), payload.size()) != header.payload_crc32) {
            ++stats.crc_errors;
            if (stats.crc_errors == 1) {
                std::fprintf(stderr, "CRC mismatch on frame %llu\n",
                             static_cast<unsigned long long>(header.seq));
            }
            continue;
        }
        if (sink) {
            fwrite(payload.data(), 1, payload.size(), sink);
        }
        if (keep_replay_units) {
            chast_tools::AccessUnit unit;
            unit.bytes.assign(payload.begin(), payload.end());
            unit.keyframe = header.keyframe;
            stats.replay_units.push_back(std::move(unit));
        }
        if (!options.record.empty()) {
            recorder.write(header, payload.data(), payload.size());
        }
        stats.bytes += payload.size();
        if (header.keyframe) {
            ++stats.keyframes;
        }

        const auto video_decode_started = std::chrono::steady_clock::now();
        frames.clear();
        chast::Error decoded =
            decoder->decode(payload.data(), payload.size(), header.pts_ms, header.keyframe,
                            frames);
        if (!decoded.ok()) {
            if (!decoder->initialized()) {
                // The stream has not reached its first sequence header. Ask
                // for an IDR instead of treating the delta frames as damage.
                if (std::chrono::steady_clock::now() - last_keyframe_request >=
                    std::chrono::seconds(1)) {
                    last_keyframe_request = std::chrono::steady_clock::now();
                    session->request_keyframe();
                }
                continue;
            }
            ++stats.decode_errors;
            if (stats.decode_errors == 1) {
                std::fprintf(stderr, "decode failed on frame %llu: %s\n",
                             static_cast<unsigned long long>(header.seq),
                             decoded.to_string().c_str());
            }
            if (stats.decode_errors >= 30) {
                return fail("too many decode failures");
            }
            continue;
        }
        for (const chast::DecodedFrame& frame : frames) {
            ++stats.decoded;
            stats.digest = chast::mix_frame_hash(stats.digest, frame.hash);
            stats.width = frame.width;
            stats.height = frame.height;
            if (stats.privacy_probe) {
                stats.last_frame_luma = frame.luma_mean;
                if (privacy_on_sent && stats.privacy_on_seen && !privacy_off_sent) {
                    ++stats.privacy_frames;
                    stats.privacy_luma_last = frame.luma_mean;
                } else if (privacy_off_sent && stats.privacy_off_seen) {
                    ++stats.privacy_frames_after_off;
                }
            }
        }
        const auto video_decode_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - video_decode_started).count();
        stats.video_decode_max_us = (std::max)(
            stats.video_decode_max_us,
            static_cast<uint64_t>((std::max)(int64_t{0}, video_decode_us)));
    }

    if (options.audio && !audio_finished.load()) {
        const auto audio_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!audio_finished.load() && std::chrono::steady_clock::now() < audio_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    if (audio_thread.joinable()) {
        if (!audio_finished.load()) {
            audio_thread.request_stop();
        }
        audio_thread.join();
    }
    stats.audio_finished = audio_finished.load();
    stats.audio_poll_gap_max_us = audio_poll_gap_max_us.load();
    stats.audio_decode_push_max_us = audio_decode_push_max_us.load();

    std::vector<chast::DecodedFrame> tail;
    drain_clipboard();
    drain_cursor();
    drain_desktop_state();
    drain_privacy_state();
    drain_sas_result();
    drain_chat();
    stop_microphone_probe();
    if (stats.file_probe && file_step != FileStep::Done) {
        // The result normally arrives while video is still streaming; if the
        // stream ended first, give the host time to answer the remaining
        // offers, including the refused ones.
        const auto file_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (file_step != FileStep::Done &&
               std::chrono::steady_clock::now() < file_deadline) {
            if (!advance_file_upload()) {
                break;
            }
            if (file_step != FileStep::Done) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (file_step != FileStep::Done && stats.error.empty()) {
            stats.error = "the file upload did not finish";
        }
    }
    if (stats.download_probe && !download_done) {
        // The host hashes, offers and streams from its own frame loop; give it
        // the same grace after video ends that the upload probe gets.
        const auto download_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!download_done && std::chrono::steady_clock::now() < download_deadline) {
            if (!advance_file_download()) {
                break;
            }
            if (!download_done) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (!download_done && stats.error.empty() && stats.download_error.empty()) {
            stats.error = "the host download did not finish";
        }
    }
    if (stats.browse_probe && browse_step != BrowseStep::Done) {
        // Every browse step waits for the host's previous answer, and the
        // final transfer runs in the host's frame loop; give the probe the
        // same grace after video ends that the other file probes get.
        const auto browse_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (browse_step != BrowseStep::Done &&
               std::chrono::steady_clock::now() < browse_deadline) {
            if (!advance_file_browse()) {
                break;
            }
            if (browse_step != BrowseStep::Done) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (browse_step != BrowseStep::Done && stats.browse_error.empty()) {
            stats.browse_error = "the shared-folder browse did not finish";
        }
    }
    if (stats.port_forward_probe && forward_step != ForwardStep::Done) {
        // The relay moves bytes on the host thread; give both halves of the
        // echo time to finish after the video stream ended.
        const auto forward_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (forward_step != ForwardStep::Done &&
               std::chrono::steady_clock::now() < forward_deadline) {
            if (!advance_port_forward()) {
                break;
            }
            if (forward_step != ForwardStep::Done) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (forward_step != ForwardStep::Done) {
            if (stats.forward_error.empty()) {
                stats.forward_error = "the port-forward probe did not finish";
            }
            if (stats.error.empty()) {
                stats.error = stats.forward_error;
            }
        }
    }
    if (stats.port_forward_local_probe &&
        local_forward_step != LocalForwardStep::Done) {
        const auto local_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (local_forward_step != LocalForwardStep::Done &&
               std::chrono::steady_clock::now() < local_deadline) {
            if (!advance_port_forward_local()) {
                break;
            }
            if (local_forward_step != LocalForwardStep::Done) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (local_forward_step != LocalForwardStep::Done) {
            if (stats.forward_local_error.empty()) {
                stats.forward_local_error = "the local port-forward probe did not finish";
            }
            if (stats.error.empty()) {
                stats.error = stats.forward_local_error;
            }
        }
        if (local_forward) {
            local_forward->stop();
            local_forward.reset();
        }
        if (local_forward_socket != INVALID_SOCKET) {
            closesocket(local_forward_socket);
            local_forward_socket = INVALID_SOCKET;
        }
    }
    if (stats.terminal_probe && terminal_step != TerminalStep::Done) {
        // The shell is a real process under ConPTY; give it time to print and
        // exit after the video stream ended.
        const auto terminal_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (terminal_step != TerminalStep::Done &&
               std::chrono::steady_clock::now() < terminal_deadline) {
            if (!advance_terminal()) {
                break;
            }
            if (terminal_step != TerminalStep::Done) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (terminal_step != TerminalStep::Done) {
            if (stats.terminal_error.empty()) {
                stats.terminal_error = "the terminal probe did not finish";
            }
            if (stats.error.empty()) {
                stats.error = stats.terminal_error;
            }
        }
    }
    if (stats.camera_probe && camera_step != CameraStep::Done) {
        // A camera and its hardware encoder need a moment to open and to
        // deliver the first access units after the video stream ended.
        const auto camera_deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(12);
        while (camera_step != CameraStep::Done &&
               std::chrono::steady_clock::now() < camera_deadline) {
            if (!advance_camera()) {
                break;
            }
            if (camera_step != CameraStep::Done) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        if (camera_step != CameraStep::Done) {
            if (stats.camera_error.empty()) {
                stats.camera_error = "the camera probe did not finish";
            }
            if (stats.error.empty()) {
                stats.error = stats.camera_error;
            }
        }
    }
    if (options.audio) {
        if (audio_decoder) {
            std::vector<chast::DecodedAudio> tail_audio;
            if (audio_decoder->flush(tail_audio).ok()) {
                count_audio(tail_audio);
                play_audio(tail_audio);
            } else {
                ++stats.audio_decode_errors;
            }
        }
    }
    if (audio_player) {
        const chast::AudioPlayerStats played = audio_player->stats();
        stats.audio_played = played.played_frames;
        stats.audio_underruns = played.underruns;
        stats.audio_starved_ms = played.starved_ms;
        stats.audio_device_starved_ms = played.device_starved_ms;
        stats.audio_device_max_gap_ms = played.device_max_gap_ms;
        stats.audio_player_input_max_gap_ms = played.input_max_gap_ms;
        stats.audio_player_input_to_render_max_ms = played.input_to_render_max_ms;
        stats.audio_render_wake_max_gap_ms = played.render_wake_max_gap_ms;
        stats.audio_late_drops = played.late_drops;
        stats.audio_tolerated_late_blocks = played.tolerated_late_blocks;
        stats.audio_overflow_drops = played.overflow_drops;
        stats.audio_reanchor_dropped_blocks = played.reanchor_dropped_blocks;
        stats.audio_reanchor_dropped_ms = played.reanchor_dropped_ms;
        stats.audio_receive = session->audio_receive_stats();
        stats.audio_player_drops = played.dropped;
        stats.audio_player_recoveries = played.recoveries;
        stats.audio_render_failures = played.render_failures;
        stats.audio_stalled_recoveries = played.stalled_recoveries;
        stats.audio_device_change_recoveries = played.device_change_recoveries;
        stats.audio_last_recovery_cause = played.last_recovery_cause;
        stats.audio_last_recovery_hresult = played.last_recovery_hresult;
        stats.audio_recovery_open_failures = played.recovery_open_failures;
        stats.audio_timing_events = played.timing_events;
        stats.audio_buffer_ms = played.buffer_ms;
        stats.audio_endpoint_buffer_ms = played.endpoint_buffer_ms;
        stats.audio_shared_low_latency = played.shared_low_latency;
        stats.audio_shared_low_latency_result = played.shared_low_latency_result;
        stats.audio_engine_period_us = played.engine_period_us;
        stats.audio_stream_latency_us = played.stream_latency_us;
        stats.audio_slack_min_ms = played.slack_min_ms;
        stats.audio_slack_max_ms = played.slack_max_ms;
        stats.audio_slack_avg_ms = played.slack_avg_ms;
        stats.audio_slack_early = played.slack_early;
        stats.audio_slack_late = played.slack_late;
        stats.audio_jitter_ms = played.jitter_ms;
        stats.audio_jitter_raises = played.jitter_raises;
        stats.audio_jitter_decays = played.jitter_decays;
        stats.audio_drift_ms = played.drift_ms;
        stats.audio_drift_corrections = played.drift_corrections;
        stats.audio_anchor_shift_ms = played.anchor_shift_ms;
        if (clock_synced) {
            stats.audio_playout_ms = chast::audio_playout_latency_ms(
                played.playout_capture_ms, played.playout_scheduled_ms, clock_offset_us);
            if (stats.audio_playout_ms >= 0.0 && stats.last_frame_age_ms >= 0.0) {
                stats.av_skew_ms = stats.audio_playout_ms - stats.last_frame_age_ms;
                stats.av_skew_available = true;
            }
        }
        if (stats.audio_player_error.empty() && !audio_player->error().empty()) {
            stats.audio_player_error = audio_player->error();
        }
        audio_player->stop();
    }
    chast::Error flushed = decoder->flush(tail);
    if (flushed.ok()) {
        for (const chast::DecodedFrame& frame : tail) {
            ++stats.decoded;
            stats.digest = chast::mix_frame_hash(stats.digest, frame.hash);
        }
    } else if (decoder->initialized()) {
        ++stats.decode_errors;
    }
    if (sink) {
        fclose(sink);
    }
    if (!options.record.empty()) {
        recorder.close();
        stats.recording = true;
        stats.record_samples = recorder.samples();
        stats.record_keyframes = recorder.keyframes();
        stats.record_skipped = recorder.skipped();
        stats.record_files = recorder.segments();
        stats.record_codecs = recorder.segment_codecs();
        stats.record_error = recorder.error();
        stats.record_ok = !recorder.failed() && stats.record_error.empty();
        // A resolution change rolls the recording into a new segment, so every
        // file is reopened and the sample counts are summed across them.
        if (stats.record_files.empty()) {
            stats.record_ok = false;
            if (stats.record_error.empty()) {
                stats.record_error = "no key frame arrived to start the recording";
            }
        }
        for (size_t i = 0; i < stats.record_files.size(); ++i) {
            uint64_t samples = 0;
            uint64_t keyframes = 0;
            std::string verify_error;
            const chast::VideoCodec expected =
                i < stats.record_codecs.size() ? stats.record_codecs[i] : stats.codec;
            if (!chast_tools::Mp4Recorder::verify(stats.record_files[i], expected, &samples,
                                                  &keyframes, &verify_error)) {
                stats.record_ok = false;
                stats.record_error = verify_error;
                break;
            }
            stats.record_verified_samples += samples;
            stats.record_verified_keyframes += keyframes;
        }
        if (stats.record_ok && stats.record_verified_samples == 0) {
            stats.record_ok = false;
            stats.record_error = "reopened files have no samples";
        }
        if (!options.quiet) {
            std::printf("receiver: recording file=%s segments=%llu samples=%llu "
                        "keyframes=%llu skipped=%llu verified-samples=%llu "
                        "verified-keyframes=%llu ok=%d%s%s\n",
                        options.record.c_str(),
                        static_cast<unsigned long long>(stats.record_files.size()),
                        static_cast<unsigned long long>(stats.record_samples),
                        static_cast<unsigned long long>(stats.record_keyframes),
                        static_cast<unsigned long long>(stats.record_skipped),
                        static_cast<unsigned long long>(stats.record_verified_samples),
                        static_cast<unsigned long long>(stats.record_verified_keyframes),
                        stats.record_ok ? 1 : 0,
                        stats.record_error.empty() ? "" : " error=",
                        stats.record_error.c_str());
        }
    }

    if (options.file_list_probe && (!file_list_before_answered || !file_list_after_checked)) {
        return fail("file list probe did not complete before the session ended");
    }

    const uint64_t elapsed_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start)
            .count());
    const uint32_t audio_rate =
        stats.audio_info.sample_rate != 0 ? stats.audio_info.sample_rate : 48000;
    stats.elapsed_seconds = static_cast<double>(elapsed_ms) / 1000.0;
    stats.audio_seconds =
        static_cast<double>(stats.audio_samples) / static_cast<double>(audio_rate);
    if (stats.audio_energy_values != 0) {
        stats.audio_rms = std::sqrt(stats.audio_energy /
                                    static_cast<double>(stats.audio_energy_values));
    }
    // Drain the last reply that may have arrived with the final frames.
    stats.latency = session->latency();
    chast::ClientStats closing;
    closing.received = stats.received;
    closing.decoded = stats.decoded;
    closing.crc_errors = stats.crc_errors;
    closing.decode_errors = stats.decode_errors;
    closing.digest = stats.digest;
    closing.elapsed_ms = elapsed_ms;
    chast::Error finished = session->finish_client(closing, std::chrono::seconds(10));
    if (!finished.ok() && stats.error.empty()) {
        stats.error = "finish: " + finished.to_string();
    }

    if (!options.quiet || !stats.error.empty()) {
        std::printf("receiver: decoder=%s codec=%s transport=%s size=%ux%u source=%ux%u "
                    "received=%llu decoded=%llu keyframes=%llu crc-errors=%llu "
                    "decode-errors=%llu gaps=%llu protocol-errors=%llu stream-updates=%llu "
                    "bytes=%llu digest=%016llX elapsed=%llu ms%s\n",
                    stats.decoder.c_str(), chast_tools::codec_name(stats.codec),
                    stats.transport.c_str(), stats.width, stats.height, stats.source_width,
                    stats.source_height,
                    static_cast<unsigned long long>(stats.received),
                    static_cast<unsigned long long>(stats.decoded),
                    static_cast<unsigned long long>(stats.keyframes),
                    static_cast<unsigned long long>(stats.crc_errors),
                    static_cast<unsigned long long>(stats.decode_errors),
                    static_cast<unsigned long long>(stats.gaps),
                    static_cast<unsigned long long>(stats.protocol_errors),
                    static_cast<unsigned long long>(stats.stream_updates),
                    static_cast<unsigned long long>(stats.bytes),
                    static_cast<unsigned long long>(stats.digest),
                    static_cast<unsigned long long>(elapsed_ms),
                    saw_video_end ? "" : " (stream did not end cleanly)");
        if (!options.quiet) {
            std::printf("receiver: rtt=%.1f ms offset=%.1f ms probes=%llu replies=%llu "
                        "frame-age=%.1f ms max-frame-age=%.1f ms target-bitrate=%u kbps "
                        "uncaptured=%llu\n",
                        stats.latency.valid ? static_cast<double>(stats.latency.rtt_us) / 1000.0
                                            : 0.0,
                        stats.latency.valid
                            ? static_cast<double>(stats.latency.offset_us) / 1000.0
                            : 0.0,
                        static_cast<unsigned long long>(stats.probes_sent),
                        static_cast<unsigned long long>(stats.latency.replies),
                        stats.last_frame_age_ms, stats.max_frame_age_ms,
                        stats.target_bitrate / 1000u,
                        static_cast<unsigned long long>(stats.frames_without_capture));
            if (options.clipboard) {
                std::printf("receiver: clipboard sent=%llu received=%llu errors=%llu\n",
                            static_cast<unsigned long long>(stats.clipboard_sent),
                            static_cast<unsigned long long>(stats.clipboard_received),
                            static_cast<unsigned long long>(stats.clipboard_errors));
            }
            if (stats.chat_probe) {
                std::printf("receiver: chat sent=%llu received=%llu errors=%llu\n",
                            static_cast<unsigned long long>(stats.chat_sent),
                            static_cast<unsigned long long>(stats.chat_received),
                            static_cast<unsigned long long>(stats.chat_errors));
            }
            if (stats.port_forward_probe) {
                if (stats.port_forward_denied) {
                    std::printf("receiver: port-forward denied=%d%s%s\n",
                                stats.forward_denied_ok ? 1 : 0,
                                stats.forward_error.empty() ? "" : " error=",
                                stats.forward_error.c_str());
                } else {
                    std::printf("receiver: port-forward code=%u sent=%llu received=%llu "
                                "echo=%d%s%s\n",
                                static_cast<unsigned>(stats.forward_code),
                                static_cast<unsigned long long>(stats.forward_bytes_sent),
                                static_cast<unsigned long long>(stats.forward_bytes_received),
                                stats.forward_echo_ok ? 1 : 0,
                                stats.forward_error.empty() ? "" : " error=",
                                stats.forward_error.c_str());
                }
            }
            if (stats.port_forward_local_probe) {
                std::printf("receiver: port-forward local port=%u bytes=%llu ok=%d%s%s\n",
                            static_cast<unsigned>(stats.forward_local_port),
                            static_cast<unsigned long long>(stats.forward_local_bytes),
                            stats.forward_local_ok ? 1 : 0,
                            stats.forward_local_error.empty() ? "" : " error=",
                            stats.forward_local_error.c_str());
            }
            if (stats.terminal_probe) {
                if (stats.terminal_denied) {
                    std::printf("receiver: terminal denied=%d%s%s\n",
                                stats.terminal_denied_ok ? 1 : 0,
                                stats.terminal_error.empty() ? "" : " error=",
                                stats.terminal_error.c_str());
                } else {
                    std::printf("receiver: terminal code=%u bytes=%llu marker=%d stop=%u%s%s\n",
                                static_cast<unsigned>(stats.terminal_code),
                                static_cast<unsigned long long>(stats.terminal_output_bytes),
                                stats.terminal_marker_ok ? 1 : 0,
                                static_cast<unsigned>(stats.terminal_stop_code),
                                stats.terminal_error.empty() ? "" : " error=",
                                stats.terminal_error.c_str());
                }
            }
            if (stats.camera_probe) {
                if (stats.camera_denied) {
                    std::printf("receiver: camera denied=%d%s%s\n",
                                stats.camera_denied_ok ? 1 : 0,
                                stats.camera_error.empty() ? "" : " error=",
                                stats.camera_error.c_str());
                } else {
                    std::printf("receiver: camera listed=%d count=%llu id=%u frames=%llu "
                                "bytes=%llu size=%ux%u stopped=%d%s%s\n",
                                stats.camera_list_ok ? 1 : 0,
                                static_cast<unsigned long long>(stats.camera_count),
                                static_cast<unsigned>(stats.camera_id),
                                static_cast<unsigned long long>(stats.camera_frames),
                                static_cast<unsigned long long>(stats.camera_bytes),
                                stats.camera_width, stats.camera_height,
                                stats.camera_stop_ok ? 1 : 0,
                                stats.camera_error.empty() ? "" : " error=",
                                stats.camera_error.c_str());
                }
            }
            std::printf("receiver: cursor updates=%llu shapes=%llu visible=%d at=%d,%d\n",
                        static_cast<unsigned long long>(stats.cursor_updates),
                        static_cast<unsigned long long>(stats.cursor_shapes),
                        stats.cursor_visible ? 1 : 0, stats.cursor_x, stats.cursor_y);
            if (options.audio) {
                std::printf("receiver: audio transport=%s announced=%d finished=%d "
                            "packets=%llu bytes=%llu gaps=%llu missing=%llu reordered=%llu "
                            "concealed=%llu crc-errors=%llu decode-errors=%llu samples=%llu "
                            "(%.2f s) rms=%.0f\n",
                            stats.audio_datagram ? "datagram" : "stream",
                            stats.audio_announced ? 1 : 0, stats.audio_finished ? 1 : 0,
                            static_cast<unsigned long long>(stats.audio_received),
                            static_cast<unsigned long long>(stats.audio_bytes),
                            static_cast<unsigned long long>(stats.audio_gaps),
                            static_cast<unsigned long long>(stats.audio_missing),
                            static_cast<unsigned long long>(stats.audio_reordered),
                            static_cast<unsigned long long>(stats.audio_concealed),
                            static_cast<unsigned long long>(stats.audio_crc_errors),
                            static_cast<unsigned long long>(stats.audio_decode_errors),
                            static_cast<unsigned long long>(stats.audio_samples),
                            stats.audio_seconds, stats.audio_rms);
                if (options.play) {
                    std::printf("receiver: audio-endpoint client3=%s result=0x%08x "
                                "engine-period=%.3f ms stream-latency=%.3f ms\n",
                                stats.audio_shared_low_latency ? "active" : "inactive",
                                static_cast<unsigned>(stats.audio_shared_low_latency_result),
                                static_cast<double>(stats.audio_engine_period_us) / 1000.0,
                                static_cast<double>(stats.audio_stream_latency_us) / 1000.0);
                    std::printf("receiver: playback played=%llu frames underruns=%llu "
                                "starved=%llu ms dropped=%llu "
                                "reanchor-dropped=%llu blocks/%llu ms recoveries=%llu "
                                "last-recovery=%s hr=0x%08x render-failures=%llu "
                                "stalled=%llu device-changes=%llu reopen-failures=%llu "
                                "buffer=%u ms endpoint=%u ms "
                                "slack=%+lld..%+lld avg=%+.1f ms early=%llu late=%llu "
                                "jit=%u ms raises=%llu decays=%llu drift=%+lld ms "
                                "steps=%llu anchor=%+lld ms%s%s\n",
                                static_cast<unsigned long long>(stats.audio_played),
                                static_cast<unsigned long long>(stats.audio_underruns),
                                static_cast<unsigned long long>(stats.audio_starved_ms),
                                static_cast<unsigned long long>(stats.audio_player_drops),
                                static_cast<unsigned long long>(
                                    stats.audio_reanchor_dropped_blocks),
                                static_cast<unsigned long long>(
                                    stats.audio_reanchor_dropped_ms),
                                static_cast<unsigned long long>(stats.audio_player_recoveries),
                                chast::audio_recovery_cause_name(stats.audio_last_recovery_cause),
                                static_cast<uint32_t>(stats.audio_last_recovery_hresult),
                                static_cast<unsigned long long>(stats.audio_render_failures),
                                static_cast<unsigned long long>(stats.audio_stalled_recoveries),
                                static_cast<unsigned long long>(stats.audio_device_change_recoveries),
                                static_cast<unsigned long long>(stats.audio_recovery_open_failures),
                                stats.audio_buffer_ms,
                                stats.audio_endpoint_buffer_ms,
                                static_cast<long long>(stats.audio_slack_min_ms),
                                static_cast<long long>(stats.audio_slack_max_ms),
                                stats.audio_slack_avg_ms,
                                static_cast<unsigned long long>(stats.audio_slack_early),
                                static_cast<unsigned long long>(stats.audio_slack_late),
                                stats.audio_jitter_ms,
                                static_cast<unsigned long long>(stats.audio_jitter_raises),
                                static_cast<unsigned long long>(stats.audio_jitter_decays),
                                static_cast<long long>(stats.audio_drift_ms),
                                static_cast<unsigned long long>(stats.audio_drift_corrections),
                                static_cast<long long>(stats.audio_anchor_shift_ms),
                                stats.audio_player_error.empty() ? "" : " error=",
                                stats.audio_player_error.c_str());
                     std::printf("receiver: audio-stages device-starved=%llu ms device-max-gap=%llu ms "
                                 "player-input-max-gap=%llu ms input-to-render-max=%llu ms "
                                 "render-wake-max-gap=%llu ms "
                                "late-accepted=%llu late-drops=%llu overflow=%llu rx-overflow=%llu rx-stale=%llu rx-peak=%zu "
                                "rx-max=%.1f ms rx-avg=%.1f ms arrival-max-gap=%.1f ms "
                                "arrival-gaps-over-100ms=%llu\n",
                                 static_cast<unsigned long long>(stats.audio_device_starved_ms),
                                 static_cast<unsigned long long>(stats.audio_device_max_gap_ms),
                                 static_cast<unsigned long long>(stats.audio_player_input_max_gap_ms),
                                 static_cast<unsigned long long>(stats.audio_player_input_to_render_max_ms),
                                 static_cast<unsigned long long>(stats.audio_render_wake_max_gap_ms),
                                static_cast<unsigned long long>(stats.audio_tolerated_late_blocks),
                                static_cast<unsigned long long>(stats.audio_late_drops),
                                static_cast<unsigned long long>(stats.audio_overflow_drops),
                                static_cast<unsigned long long>(stats.audio_receive.overflow_drops),
                                static_cast<unsigned long long>(stats.audio_receive.stale_drops),
                                stats.audio_receive.peak_queued,
                                static_cast<double>(stats.audio_receive.max_residence_us) / 1000.0,
                                stats.audio_receive.dequeued == 0 ? 0.0 :
                                    static_cast<double>(stats.audio_receive.residence_us) /
                                        stats.audio_receive.dequeued / 1000.0,
                                static_cast<double>(stats.audio_receive.max_arrival_gap_us) / 1000.0,
                                static_cast<unsigned long long>(stats.audio_receive.arrival_gaps_over_100ms));
                    if (stats.audio_playout_ms >= 0.0) {
                        if (stats.last_frame_age_ms >= 0.0) {
                            std::printf("receiver: av audio-latency=%.1f ms "
                                        "av-skew=%+.1f ms (positive means audio later)\n",
                                        stats.audio_playout_ms, stats.av_skew_ms);
                        } else {
                            std::printf("receiver: av audio-latency=%.1f ms\n",
                                        stats.audio_playout_ms);
                        }
                    }
                }
            }
            if (options.microphone) {
                std::printf("receiver: microphone announced=%d started=%d stopped=%d "
                            "packets=%llu bytes=%llu dropped=%llu send-errors=%llu "
                            "format=%s %u Hz %u ch\n",
                            stats.microphone_announced ? 1 : 0,
                            stats.microphone_started ? 1 : 0,
                            stats.microphone_stopped ? 1 : 0,
                            static_cast<unsigned long long>(stats.microphone_packets),
                            static_cast<unsigned long long>(stats.microphone_bytes),
                            static_cast<unsigned long long>(stats.microphone_dropped),
                            static_cast<unsigned long long>(stats.microphone_send_errors),
                            audio_codec_name(stats.microphone_info.codec),
                            stats.microphone_info.sample_rate,
                            stats.microphone_info.channels);
            }
        }
    }
    if (carrier_bridge && !options.quiet) {
        const chast::CarrierBridgeStats carrier_stats = carrier_bridge->stats();
        std::printf("carrier: %s datagrams out=%llu in=%llu bytes out=%llu in=%llu%s%s\n",
                    stats.transport.c_str(),
                    static_cast<unsigned long long>(carrier_stats.to_carrier_datagrams),
                    static_cast<unsigned long long>(carrier_stats.from_carrier_datagrams),
                    static_cast<unsigned long long>(carrier_stats.to_carrier_bytes),
                    static_cast<unsigned long long>(carrier_stats.from_carrier_bytes),
                    carrier_bridge->error().empty() ? "" : " stopped: ",
                    carrier_bridge->error().c_str());
    }
    stats.ok = stats.error.empty() && stats.received > 0 && stats.decoded > 0 &&
               stats.crc_errors == 0 && stats.decode_errors == 0 && stats.gaps == 0 &&
               stats.protocol_errors == 0 && stats.input_errors == 0 &&
               stats.clipboard_errors == 0 && saw_video_end;
    if (options.audio) {
        const double video_seconds = static_cast<double>(elapsed_ms) / 1000.0;
        // Datagram audio may lose packets; the floor still catches a transport
        // that silently stopped carrying sound.
        const double audio_floor =
            stats.audio_datagram ? (std::min)(video_seconds - 1.0, video_seconds * 0.9)
                                 : video_seconds - 1.0;
        stats.ok = stats.ok && stats.audio_announced && stats.audio_finished &&
                   stats.audio_received > 0 && stats.audio_crc_errors == 0 &&
                   stats.audio_decode_errors == 0 &&
                   (stats.audio_datagram || stats.audio_gaps == 0) &&
                   stats.audio_protocol_errors == 0 && stats.audio_seconds > audio_floor &&
                   stats.audio_seconds < video_seconds + 1.0 && stats.audio_rms > 1000.0 &&
                   stats.audio_rms < 15000.0;
    }
    if (options.play) {
        stats.ok = stats.ok && stats.audio_player_error.empty() && stats.audio_played > 0;
    }
    if (options.audio_continuity_budget.enabled()) {
        chast::AudioContinuityMetrics metrics;
        metrics.starved_ms = stats.audio_starved_ms;
        metrics.device_max_gap_ms = stats.audio_device_max_gap_ms;
        metrics.dropped_blocks = stats.audio_player_drops;
        metrics.av_skew_ms = stats.av_skew_ms;
        metrics.av_skew_available = stats.av_skew_available;
        const auto violations = chast::audio_continuity_violations(
            options.audio_continuity_budget, metrics);
        // Keep gate evidence visible with --quiet; otherwise a failed budget
        // hides the measured value needed to compare repeated runs.
        std::printf("audio-continuity: starved=%llu ms device-max-gap=%llu ms "
                    "dropped=%llu av-skew=%+.1f ms available=%d budget=%s\n",
                    static_cast<unsigned long long>(metrics.starved_ms),
                    static_cast<unsigned long long>(metrics.device_max_gap_ms),
                    static_cast<unsigned long long>(metrics.dropped_blocks),
                    metrics.av_skew_ms, metrics.av_skew_available ? 1 : 0,
                    violations.empty() ? "PASS" : "FAIL");
        if (!violations.empty()) {
            stats.ok = false;
            std::string detail = "audio continuity budget failed: ";
            for (size_t i = 0; i < violations.size(); ++i) {
                if (i != 0) detail += "; ";
                detail += violations[i];
            }
            if (stats.error.empty()) stats.error = std::move(detail);
            else stats.error += "; " + detail;
        }
    }
    if (options.microphone) {
        stats.ok = stats.ok && stats.microphone_announced && stats.microphone_started &&
                   stats.microphone_stopped && stats.microphone_packets > 0 &&
                   stats.microphone_send_errors == 0;
    }
    return stats;
}

struct StreamDigest {
    uint64_t units = 0;
    uint64_t decoded = 0;
    uint64_t errors = 0;
    uint64_t digest = chast::kFrameDigestSeed;
    UINT width = 0;
    UINT height = 0;
    std::string error;
};

// Decodes access units that are already separated and folds the picture
// hashes in order. The live receiver uses this for VP9, whose frames carry no
// delimiter that an offline split could find.
StreamDigest digest_unit_list(const std::vector<chast_tools::AccessUnit>& units,
                              chast::VideoCodec codec, chast::VideoChroma chroma) {
    StreamDigest result;
    result.units = units.size();
    if (units.empty()) {
        result.error = "the saved stream has no access units";
        return result;
    }

    chast::DecoderConfig config;
    config.codec = codec;
    config.chroma = chroma;
    std::string error;
    std::unique_ptr<chast::IVideoDecoder> decoder = chast::create_decoder(config, &error);
    if (!decoder) {
        result.error = "decoder creation failed: " + error;
        return result;
    }

    std::vector<chast::DecodedFrame> frames;
    for (size_t i = 0; i < units.size(); ++i) {
        frames.clear();
        chast::Error decoded = decoder->decode(units[i].bytes.data(), units[i].bytes.size(),
                                               static_cast<uint64_t>(i) * 33,
                                               units[i].keyframe, frames);
        if (!decoded.ok() && units[i].keyframe && decoder->initialized()) {
            // A resolution change arrives as a key frame carrying a new
            // sequence header, which the live receiver applies by rebuilding
            // its decoder. This replay has no StreamInfo, so retry the unit on
            // a fresh decoder: the key frame is a complete re-entry point.
            decoder = chast::create_decoder(config, &error);
            if (!decoder) {
                result.error = "decoder recreation failed: " + error;
                return result;
            }
            frames.clear();
            decoded = decoder->decode(units[i].bytes.data(), units[i].bytes.size(),
                                      static_cast<uint64_t>(i) * 33, units[i].keyframe,
                                      frames);
        }
        if (!decoded.ok()) {
            ++result.errors;
            if (!decoder->initialized()) {
                continue;
            }
        }
        for (const chast::DecodedFrame& frame : frames) {
            ++result.decoded;
            result.digest = chast::mix_frame_hash(result.digest, frame.hash);
            result.width = frame.width;
            result.height = frame.height;
        }
    }
    std::vector<chast::DecodedFrame> tail;
    if (decoder->flush(tail).ok()) {
        for (const chast::DecodedFrame& frame : tail) {
            ++result.decoded;
            result.digest = chast::mix_frame_hash(result.digest, frame.hash);
        }
    }
    return result;
}

// Replays a saved elementary stream the way chast-decode does: split at AUDs,
// decode each access unit, fold the picture hashes in order. VP9 and AV1 have
// no Annex B framing, so a raw saved file cannot be replayed this way; the
// caller must keep the received unit boundaries (verify does).
StreamDigest digest_saved_stream(const std::string& path, chast::VideoCodec codec) {
    StreamDigest result;
    if (codec == chast::VideoCodec::Av1 || codec == chast::VideoCodec::Vp9) {
        result.error = std::string(chast_tools::codec_name(codec)) +
                       " has no Annex B delimiter; saved-stream replay supports H.264 and "
                       "HEVC only";
        return result;
    }
    FILE* input = nullptr;
    if (fopen_s(&input, path.c_str(), "rb") != 0 || !input) {
        result.error = "cannot open " + path;
        return result;
    }
    std::vector<uint8_t> data;
    uint8_t chunk[64 * 1024];
    for (;;) {
        const size_t got = fread(chunk, 1, sizeof(chunk), input);
        data.insert(data.end(), chunk, chunk + got);
        if (got != sizeof(chunk)) {
            break;
        }
    }
    fclose(input);

    return digest_unit_list(chast_tools::split_access_units(data, codec), codec,
                            chast::VideoChroma::Yuv420);
}

// Starts a second server and connects to it with a deliberately wrong pin.
// The TLS callback must refuse the certificate before any Hello is exchanged.
bool pinned_client_rejects_other_identity(uint16_t port, std::string* detail) {
    chast::QuicServerConfig server_config;
    server_config.bind_address = "127.0.0.1";
    server_config.port = port;
    server_config.idle_timeout_ms = 3000;
    std::string error;
    std::unique_ptr<chast::QuicSession> server =
        chast::QuicSession::create_server(server_config, &error);
    if (!server) {
        *detail = "server: " + error;
        return false;
    }
    std::thread waiting([&] { server->wait_for_client(std::chrono::seconds(3)); });

    chast::QuicClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = port;
    client_config.idle_timeout_ms = 3000;
    client_config.pinned_fingerprint.assign(64, '0');
    std::unique_ptr<chast::QuicSession> client =
        chast::QuicSession::create_client(client_config, &error);
    bool rejected = false;
    if (!client) {
        *detail = "client: " + error;
    } else {
        const chast::Error connected = client->connect(std::chrono::seconds(5));
        rejected = !connected.ok();
        *detail = connected.to_string();
    }
    waiting.join();
    return rejected;
}

struct ProbeClient {
    bool ok = false;
    chast::Status status = chast::Status::Ok;
    std::string error;
};

// Runs one full connect + Hello against `port`.
ProbeClient probe_handshake(uint16_t port, const std::string& pin, const std::string& token,
                            std::chrono::milliseconds timeout) {
    ProbeClient result;
    chast::QuicClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = port;
    client_config.idle_timeout_ms = 3000;
    client_config.pinned_fingerprint = pin;
    client_config.access_token = token;
    std::string error;
    std::unique_ptr<chast::QuicSession> client =
        chast::QuicSession::create_client(client_config, &error);
    if (!client) {
        result.error = "client: " + error;
        return result;
    }
    const chast::Error connected = client->connect(std::chrono::seconds(5));
    if (!connected.ok()) {
        result.status = connected.status();
        result.error = connected.to_string();
        return result;
    }
    chast::ServerInfo info;
    const chast::Error handshaken = client->handshake(info, timeout, chast::kDisplayAuto);
    result.ok = handshaken.ok();
    result.status = handshaken.status();
    result.error = handshaken.to_string();
    return result;
}

// A peer that connects but never sends its Hello must not hold the single
// session slot: the server closes it after hello_timeout_ms and serves the
// next viewer.
bool pre_hello_timeout_works(uint16_t port, std::string* detail) {
    chast::QuicServerConfig server_config;
    server_config.bind_address = "127.0.0.1";
    server_config.port = port;
    server_config.idle_timeout_ms = 5000;
    server_config.hello_timeout_ms = 400;
    std::string error;
    std::unique_ptr<chast::QuicSession> server =
        chast::QuicSession::create_server(server_config, &error);
    if (!server) {
        *detail = "server: " + error;
        return false;
    }
    const std::string pin = server->server_fingerprint();
    chast::Error waited = chast::Error::success();
    std::thread waiting([&] {
        waited = server->wait_for_client(std::chrono::seconds(4));
        if (waited.ok()) {
            chast::ServerInfo info;
            info.width = 640;
            info.height = 480;
            info.source_width = 640;
            info.source_height = 480;
            info.framerate = 30;
            waited = server->announce(info);
        }
    });

    chast::QuicClientConfig silent_config;
    silent_config.host = "127.0.0.1";
    silent_config.port = port;
    silent_config.idle_timeout_ms = 5000;
    silent_config.pinned_fingerprint = pin;
    std::unique_ptr<chast::QuicSession> silent =
        chast::QuicSession::create_client(silent_config, &error);
    if (!silent) {
        waiting.join();
        *detail = "client: " + error;
        return false;
    }
    const chast::Error connected = silent->connect(std::chrono::seconds(2));
    if (!connected.ok()) {
        waiting.join();
        *detail = "silent client connect: " + connected.to_string();
        return false;
    }
    // Long enough for the 400 ms deadline plus the shutdown handshake.
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    const ProbeClient second = probe_handshake(port, pin, "", std::chrono::seconds(2));
    waiting.join();
    if (!waited.ok()) {
        *detail = "wait: " + waited.to_string();
        return false;
    }
    if (!second.ok) {
        *detail = "second viewer: " + second.error;
        return false;
    }
    return true;
}

// Token and approval, on their own server so the main loopback stays a plain
// accepted session: a wrong token is refused with a reason, then an operator
// who declines the first viewer and accepts the second gets exactly that.
bool access_control_works(uint16_t port, std::string* detail) {
    {
        chast::QuicServerConfig server_config;
        server_config.bind_address = "127.0.0.1";
        server_config.port = port;
        server_config.idle_timeout_ms = 3000;
        server_config.access_token = "the-right-token";
        std::string error;
        std::unique_ptr<chast::QuicSession> server =
            chast::QuicSession::create_server(server_config, &error);
        if (!server) {
            *detail = "server: " + error;
            return false;
        }
        const std::string pin = server->server_fingerprint();
        std::thread waiting([&] { server->wait_for_client(std::chrono::seconds(2)); });
        const ProbeClient client =
            probe_handshake(port, pin, "the-wrong-token", std::chrono::seconds(3));
        waiting.join();
        if (client.status != chast::Status::PermissionDenied ||
            client.error.find("token") == std::string::npos) {
            *detail = "wrong token was not refused by name: " + client.error;
            return false;
        }
    }

    const uint16_t approval_port = static_cast<uint16_t>(port + 1);
    chast::QuicServerConfig server_config;
    server_config.bind_address = "127.0.0.1";
    server_config.port = approval_port;
    server_config.idle_timeout_ms = 3000;
    server_config.access_token = "approval-token";
    int decisions = 0;
    server_config.approve_client = [&decisions](const chast::ClientRequest& request) {
        return chast::ClientApproval{++decisions > 1, request.permissions};
    };
    std::string error;
    std::unique_ptr<chast::QuicSession> server =
        chast::QuicSession::create_server(server_config, &error);
    if (!server) {
        *detail = "approval server: " + error;
        return false;
    }
    const std::string pin = server->server_fingerprint();
    std::thread serving([&] {
        if (!server->wait_for_client(std::chrono::seconds(15)).ok()) {
            return;
        }
        chast::ServerInfo info;
        info.width = 64;
        info.height = 64;
        info.source_width = 64;
        info.source_height = 64;
        info.framerate = 30;
        info.bitrate = 100000;
        info.encoder = "approval probe";
        server->announce(info);
    });
    const ProbeClient declined =
        probe_handshake(approval_port, pin, "approval-token", std::chrono::seconds(3));
    ProbeClient approved;
    // The refusal closes the old connection and frees the slot on the
    // server's thread; retrying absorbs that hand-off.
    const auto approval_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!approved.ok && std::chrono::steady_clock::now() < approval_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        approved = probe_handshake(approval_port, pin, "approval-token",
                                   std::chrono::seconds(3));
    }
    serving.join();
    if (declined.status != chast::Status::PermissionDenied ||
        declined.error.find("declined") == std::string::npos) {
        *detail = "the declined viewer was not told why: " + declined.error;
        return false;
    }
    if (!approved.ok) {
        *detail = "the approved viewer did not connect: " + approved.error;
        return false;
    }
    if (decisions != 2) {
        *detail = "the approval callback ran " + std::to_string(decisions) + " times";
        return false;
    }

    // A one-time token is spent by the first accepted Hello: the next viewer
    // presenting it is refused by name rather than silently failing.
    const uint16_t spent_port = static_cast<uint16_t>(port + 2);
    {
        chast::QuicServerConfig spent_config;
        spent_config.bind_address = "127.0.0.1";
        spent_config.port = spent_port;
        spent_config.idle_timeout_ms = 3000;
        spent_config.access_token = "one-shot";
        std::string spent_error;
        std::unique_ptr<chast::QuicSession> spent =
            chast::QuicSession::create_server(spent_config, &spent_error);
        if (!spent) {
            *detail = "one-time server: " + spent_error;
            return false;
        }
        const std::string spent_pin = spent->server_fingerprint();
        std::thread spending([&] {
            if (!spent->wait_for_client(std::chrono::seconds(10)).ok()) {
                return;
            }
            chast::ServerInfo info;
            info.width = 64;
            info.height = 64;
            info.source_width = 64;
            info.source_height = 64;
            info.framerate = 30;
            info.bitrate = 100000;
            info.encoder = "one-time probe";
            spent->announce(info);
            // The first viewer leaves on its own; waiting again re-arms the
            // session so the second Hello reaches the token check.
            spent->wait_for_client(std::chrono::seconds(5));
        });
        const ProbeClient first =
            probe_handshake(spent_port, spent_pin, "one-shot", std::chrono::seconds(3));
        ProbeClient second;
        const auto spent_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (second.status != chast::Status::PermissionDenied &&
               std::chrono::steady_clock::now() < spent_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            second = probe_handshake(spent_port, spent_pin, "one-shot",
                                     std::chrono::seconds(3));
        }
        spending.join();
        if (!first.ok) {
            *detail = "the first one-time viewer did not connect: " + first.error;
            return false;
        }
        if (second.status != chast::Status::PermissionDenied ||
            second.error.find("already used") == std::string::npos) {
            *detail = "the spent token was not refused by name: " + second.error;
            return false;
        }
    }
    return true;
}

// Authentication and permissions on their own server: a refused password is
// named, approval can only reduce the mask, and a mid-session revocation
// reaches the viewer and gates the transport on both ends (and can be
// restored, but only up to the grant that was approved).
bool auth_and_permissions_work(uint16_t port, std::string* detail) {
    auto make_client = [](uint16_t target_port, const std::string& pin,
                          const std::string& password) {
        chast::QuicClientConfig config;
        config.host = "127.0.0.1";
        config.port = target_port;
        config.idle_timeout_ms = 3000;
        config.pinned_fingerprint = pin;
        config.password = password;
        return config;
    };

    // 1. The policy hook refuses a wrong password with its own code.
    {
        chast::QuicServerConfig server_config;
        server_config.bind_address = "127.0.0.1";
        server_config.port = port;
        server_config.idle_timeout_ms = 3000;
        server_config.allow_input = true;
        server_config.dry_run_input = true;
        server_config.stop_after_denial = true;
        server_config.authenticate = [](const chast::ClientRequest& request) {
            chast::ClientAuthResult result;
            if (request.hello.password != "open-sesame") {
                result.denial = chast::AccessDenial::WrongPassword;
                result.reason = "the password was wrong";
                return result;
            }
            result.action = chast::ClientAuthAction::Allow;
            result.permissions = chast::kPermissionInput | chast::kPermissionClipboard;
            return result;
        };
        std::string error;
        std::unique_ptr<chast::QuicSession> server =
            chast::QuicSession::create_server(server_config, &error);
        if (!server) {
            *detail = "password server: " + error;
            return false;
        }
        const std::string pin = server->server_fingerprint();
        chast::Status wait_status = chast::Status::Ok;
        std::string wait_error;
        std::thread waiting([&] {
            const chast::Error waited = server->wait_for_client(std::chrono::seconds(10));
            wait_status = waited.status();
            wait_error = waited.message();
        });
        chast::QuicClientConfig client_config = make_client(port, pin, "wrong");
        std::unique_ptr<chast::QuicSession> client =
            chast::QuicSession::create_client(client_config, &error);
        chast::ServerInfo info;
        chast::Error refused =
            client ? client->connect(std::chrono::seconds(5))
                   : chast::Error(chast::Status::InvalidCall, "client: " + error);
        if (refused.ok()) {
            refused = client->handshake(info, std::chrono::seconds(5));
        }
        const std::optional<chast::AccessDenial> code =
            client ? client->denial() : std::nullopt;
        client.reset();
        waiting.join();
        if (refused.status() != chast::Status::PermissionDenied ||
            code != chast::AccessDenial::WrongPassword ||
            refused.message().find("password was wrong") == std::string::npos) {
            *detail = "the wrong password was not named: " + refused.to_string() +
                      (code ? " (code " + std::to_string(static_cast<int>(*code)) + ")"
                            : " (no denial code)") +
                      ", server wait: " + chast::to_string(wait_status) + " " + wait_error;
            return false;
        }
        if (wait_status != chast::Status::PermissionDenied) {
            *detail = "stop_after_denial did not end the wait: " + chast::to_string(wait_status) +
                      " " + wait_error;
            return false;
        }
    }

    // 2. Approval returns a smaller mask than authentication allowed.
    {
        const uint16_t approval_port = static_cast<uint16_t>(port + 1);
        chast::QuicServerConfig server_config;
        server_config.bind_address = "127.0.0.1";
        server_config.port = approval_port;
        server_config.idle_timeout_ms = 3000;
        server_config.allow_input = true;
        server_config.allow_clipboard = true;
        server_config.dry_run_input = true;
        server_config.authenticate = [](const chast::ClientRequest& request) {
            chast::ClientAuthResult result;
            result.action = request.hello.password == "open-sesame"
                                ? chast::ClientAuthAction::RequireApproval
                                : chast::ClientAuthAction::Deny;
            result.permissions = chast::kPermissionInput | chast::kPermissionClipboard;
            return result;
        };
        server_config.approve_client = [](const chast::ClientRequest&) {
            // The operator allows input only.
            return chast::ClientApproval{true, chast::kPermissionInput};
        };
        std::string error;
        std::unique_ptr<chast::QuicSession> server =
            chast::QuicSession::create_server(server_config, &error);
        if (!server) {
            *detail = "approval server: " + error;
            return false;
        }
        const std::string pin = server->server_fingerprint();
        std::thread serving([&] {
            if (!server->wait_for_client(std::chrono::seconds(10)).ok()) {
                return;
            }
            chast::ServerInfo info;
            info.width = 64;
            info.height = 64;
            info.source_width = 64;
            info.source_height = 64;
            info.framerate = 30;
            info.bitrate = 100000;
            info.encoder = "approval mask probe";
            server->announce(info);
        });
        chast::QuicClientConfig client_config = make_client(approval_port, pin, "open-sesame");
        std::unique_ptr<chast::QuicSession> client =
            chast::QuicSession::create_client(client_config, &error);
        chast::ServerInfo info;
        chast::Error handshaken =
            client ? client->connect(std::chrono::seconds(5))
                   : chast::Error(chast::Status::InvalidCall, "client: " + error);
        if (handshaken.ok()) {
            handshaken = client->handshake(info, std::chrono::seconds(5));
        }
        serving.join();
        if (!handshaken.ok()) {
            *detail = "the approval viewer did not connect: " + handshaken.to_string();
            return false;
        }
        if (!info.input_enabled || info.clipboard_enabled) {
            *detail = "the approval mask was not applied to HelloAck";
            return false;
        }
        if (server->permissions() != chast::kPermissionInput) {
            *detail = "the server kept a permission the operator did not allow";
            return false;
        }
        if (client->send_clipboard(1, "not allowed").status() !=
            chast::Status::PermissionDenied) {
            *detail = "the viewer sent clipboard without permission";
            return false;
        }
    }

    // 3. Live revocation and restore inside the approved ceiling.
    {
        const uint16_t live_port = static_cast<uint16_t>(port + 2);
        chast::QuicServerConfig server_config;
        server_config.bind_address = "127.0.0.1";
        server_config.port = live_port;
        server_config.idle_timeout_ms = 3000;
        server_config.allow_input = true;
        server_config.allow_clipboard = true;
        server_config.dry_run_input = true;
        server_config.authenticate = [](const chast::ClientRequest&) {
            chast::ClientAuthResult result;
            result.action = chast::ClientAuthAction::Allow;
            result.permissions = chast::kPermissionInput | chast::kPermissionClipboard;
            return result;
        };
        std::string error;
        std::unique_ptr<chast::QuicSession> server =
            chast::QuicSession::create_server(server_config, &error);
        if (!server) {
            *detail = "permission server: " + error;
            return false;
        }
        const std::string pin = server->server_fingerprint();
        bool live_ok = true;
        std::string live_error;
        std::thread serving([&] {
            if (!server->wait_for_client(std::chrono::seconds(10)).ok()) {
                live_ok = false;
                live_error = "the viewer did not connect";
                return;
            }
            chast::ServerInfo info;
            info.width = 64;
            info.height = 64;
            info.source_width = 64;
            info.source_height = 64;
            info.framerate = 30;
            info.bitrate = 100000;
            info.encoder = "permission probe";
            if (chast::Error announced = server->announce(info); !announced.ok()) {
                live_ok = false;
                live_error = "announce: " + announced.to_string();
                return;
            }
            // Give the client time to leave handshake() before the update.
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            if (chast::Error revoked =
                    server->set_permissions(chast::kPermissionClipboard);
                !revoked.ok()) {
                live_ok = false;
                live_error = "revoke input: " + revoked.to_string();
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            if (chast::Error restored = server->set_permissions(
                    chast::kPermissionInput | chast::kPermissionClipboard);
                !restored.ok()) {
                live_ok = false;
                live_error = "restore input: " + restored.to_string();
                return;
            }
            // A mask above the approved ceiling is clamped, not sent.
            server->set_permissions(chast::kPermissionAll);
            if (server->permissions() !=
                (chast::kPermissionInput | chast::kPermissionClipboard)) {
                live_ok = false;
                live_error = "the ceiling did not clamp an oversized mask";
            }
        });

        chast::QuicClientConfig client_config = make_client(live_port, pin, "open-sesame");
        std::unique_ptr<chast::QuicSession> client =
            chast::QuicSession::create_client(client_config, &error);
        chast::ServerInfo info;
        bool client_ok = client && client->connect(std::chrono::seconds(5)).ok() &&
                         client->handshake(info, std::chrono::seconds(5)).ok();
        auto wait_for_mask = [&](chast::PermissionMask expected) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                chast::PermissionMask mask = 0;
                if (client && client->take_permission_update(mask) && mask == expected) {
                    return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            return false;
        };
        auto mouse_move = [] {
            chast::InputEvent event;
            event.kind = chast::InputKind::Mouse;
            event.mouse.action = chast::MouseAction::Move;
            event.mouse.x = 10;
            event.mouse.y = 10;
            return event;
        };
        if (!client_ok) {
            *detail = "the live-permission viewer did not connect";
            client.reset();
            serving.join();
            return false;
        }
        if (!client->send_input(mouse_move()).ok()) {
            *detail = "the initial input grant was not usable";
            client.reset();
            serving.join();
            return false;
        }
        if (!wait_for_mask(chast::kPermissionClipboard)) {
            *detail = "the viewer did not see the input revocation";
            client.reset();
            serving.join();
            return false;
        }
        if (client->send_input(mouse_move()).status() != chast::Status::PermissionDenied) {
            *detail = "the viewer sent input after the revocation";
            client.reset();
            serving.join();
            return false;
        }
        if (!wait_for_mask(chast::kPermissionInput | chast::kPermissionClipboard)) {
            *detail = "the viewer did not see the input restored";
            client.reset();
            serving.join();
            return false;
        }
        if (!client->send_input(mouse_move()).ok()) {
            *detail = "input stayed gated after the restore";
            client.reset();
            serving.join();
            return false;
        }
        client.reset();
        serving.join();
        if (!live_ok) {
            *detail = live_error;
            return false;
        }
    }
    return true;
}

// The operator prompt blocks wait_for_client() on the host thread. A viewer
// whose handshake times out disconnects while that prompt is still open; the
// transport must expose that through ClientRequest::peer_alive, refuse the
// dead session even if the prompt answers "allow", and keep the listener ready
// for the next client.
bool approval_liveness_works(uint16_t port, std::string* detail) {
    chast::QuicServerConfig server_config;
    server_config.bind_address = "127.0.0.1";
    server_config.port = port;
    server_config.idle_timeout_ms = 3000;
    server_config.allow_input = true;
    server_config.dry_run_input = true;
    server_config.authenticate = [](const chast::ClientRequest&) {
        chast::ClientAuthResult result;
        result.action = chast::ClientAuthAction::RequireApproval;
        result.permissions = chast::kPermissionInput;
        return result;
    };
    std::atomic<int> approvals{0};
    std::atomic<bool> saw_peer_gone{false};
    server_config.approve_client = [&](const chast::ClientRequest& request) {
        if (approvals.fetch_add(1) == 0) {
            // Stand in for an operator who takes longer than the viewer's
            // handshake timeout: wait until the transport reports the peer
            // gone, then approve anyway. The transport owns the final check.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
            while (request.peer_alive && request.peer_alive() &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            saw_peer_gone = !request.peer_alive || !request.peer_alive();
        }
        return chast::ClientApproval{true, request.permissions};
    };
    std::string error;
    std::unique_ptr<chast::QuicSession> server =
        chast::QuicSession::create_server(server_config, &error);
    if (!server) {
        *detail = "approval-liveness server: " + error;
        return false;
    }
    const std::string pin = server->server_fingerprint();
    auto make_client = [&] {
        chast::QuicClientConfig config;
        config.host = "127.0.0.1";
        config.port = port;
        config.idle_timeout_ms = 3000;
        config.pinned_fingerprint = pin;
        return config;
    };

    chast::Error first_wait = chast::Error::success();
    chast::Error second_wait = chast::Error::success();
    std::atomic<bool> second_wait_started{false};
    bool second_announced = false;
    std::thread serving([&] {
        first_wait = server->wait_for_client(std::chrono::seconds(3));
        second_wait_started = true;
        second_wait = server->wait_for_client(std::chrono::seconds(5));
        if (second_wait.ok()) {
            chast::ServerInfo info;
            info.width = 64;
            info.height = 64;
            info.source_width = 64;
            info.source_height = 64;
            info.framerate = 30;
            info.bitrate = 100000;
            info.encoder = "approval liveness probe";
            second_announced = server->announce(info).ok();
        }
    });

    // The first viewer gives up on the handshake and disconnects while the
    // approval callback is still waiting.
    std::unique_ptr<chast::QuicSession> first =
        chast::QuicSession::create_client(make_client(), &error);
    chast::ServerInfo info;
    chast::Error handshaken =
        first ? first->connect(std::chrono::seconds(5))
              : chast::Error(chast::Status::InvalidCall, "client: " + error);
    if (handshaken.ok()) {
        handshaken = first->handshake(info, std::chrono::milliseconds(800));
    }
    first.reset();

    const auto started_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!second_wait_started && std::chrono::steady_clock::now() < started_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!second_wait_started) {
        serving.join();
        *detail = "the listener did not return to waiting after a dead approval";
        return false;
    }

    // A second viewer must still be served: the dead session released its
    // connection slot instead of leaving the listener stuck.
    std::unique_ptr<chast::QuicSession> second =
        chast::QuicSession::create_client(make_client(), &error);
    chast::ServerInfo second_info;
    bool second_ok = second && second->connect(std::chrono::seconds(5)).ok() &&
                     second->handshake(second_info, std::chrono::seconds(5)).ok();
    second.reset();
    serving.join();

    if (handshaken.ok()) {
        *detail = "the first viewer's handshake succeeded while approval was pending";
        return false;
    }
    if (!saw_peer_gone) {
        *detail = "the approval request never saw the viewer leave";
        return false;
    }
    if (approvals.load() != 2) {
        *detail = "the approval callback ran " + std::to_string(approvals.load()) +
                  " times, expected 2";
        return false;
    }
    if (first_wait.status() != chast::Status::WaitTimeout) {
        *detail = "a viewer that left during approval was admitted: " +
                  chast::to_string(first_wait.status()) + " " + first_wait.message();
        return false;
    }
    if (!second_wait.ok() || !second_announced || !second_ok) {
        *detail = "the listener did not serve the next viewer: second wait " +
                  second_wait.to_string() +
                  (second_ok ? "" : ", client handshake failed") +
                  (second_announced ? "" : ", announce failed");
        return false;
    }
    return true;
}

// A server whose clipboard gate is closed must not send text and must drop a
// viewer's updates instead of failing the session.
bool clipboard_gate_works(uint16_t port, std::string* detail) {
    chast::QuicServerConfig server_config;
    server_config.bind_address = "127.0.0.1";
    server_config.port = port;
    server_config.idle_timeout_ms = 3000;
    server_config.allow_clipboard = false;
    std::string error;
    std::unique_ptr<chast::QuicSession> server =
        chast::QuicSession::create_server(server_config, &error);
    if (!server) {
        *detail = "server: " + error;
        return false;
    }
    const std::string pin = server->server_fingerprint();
    std::thread serving([&] {
        if (!server->wait_for_client(std::chrono::seconds(5)).ok()) {
            return;
        }
        chast::ServerInfo info;
        info.width = 64;
        info.height = 64;
        info.source_width = 64;
        info.source_height = 64;
        info.framerate = 30;
        info.bitrate = 100000;
        info.encoder = "clipboard probe";
        server->announce(info);
    });

    chast::QuicClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = port;
    client_config.idle_timeout_ms = 3000;
    client_config.pinned_fingerprint = pin;
    std::unique_ptr<chast::QuicSession> client =
        chast::QuicSession::create_client(client_config, &error);
    if (!client) {
        *detail = "client: " + error;
        serving.join();
        return false;
    }
    if (chast::Error connected = client->connect(std::chrono::seconds(5)); !connected.ok()) {
        *detail = "connect: " + connected.to_string();
        serving.join();
        return false;
    }
    chast::ServerInfo info;
    if (chast::Error handshaken =
            client->handshake(info, std::chrono::seconds(5), chast::kDisplayAuto);
        !handshaken.ok()) {
        *detail = "handshake: " + handshaken.to_string();
        serving.join();
        return false;
    }
    if (info.clipboard_enabled) {
        *detail = "HelloAck announced clipboard despite the closed gate";
        serving.join();
        return false;
    }
    if (server->send_clipboard(1, "server must not send").status() !=
        chast::Status::PermissionDenied) {
        *detail = "the closed server accepted its own clipboard send";
        serving.join();
        return false;
    }
    if (client->send_clipboard(1, "viewer update is dropped").status() !=
        chast::Status::PermissionDenied) {
        *detail = "the viewer sent despite the closed gate";
        serving.join();
        return false;
    }
    // The control stream and the server's handler run on transport threads;
    // give them a moment to deliver and drop the message.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    if (server->clipboard_updates_received() != 0) {
        *detail = "the closed server queued a viewer update";
        serving.join();
        return false;
    }
    serving.join();
    return true;
}

// Annotation is a draw-only control path: it must cross the real QUIC control
// stream and preserve message order even when input permission is closed.
bool annotation_roundtrip_works(uint16_t port, std::string* detail) {
    chast::QuicServerConfig server_config;
    server_config.bind_address = "127.0.0.1";
    server_config.port = port;
    server_config.idle_timeout_ms = 3000;
    server_config.allow_input = false;
    std::string error;
    std::unique_ptr<chast::QuicSession> server =
        chast::QuicSession::create_server(server_config, &error);
    if (!server) {
        *detail = "server: " + error;
        return false;
    }
    const std::string pin = server->server_fingerprint();
    std::thread serving([&] {
        if (!server->wait_for_client(std::chrono::seconds(5)).ok()) {
            return;
        }
        chast::ServerInfo info;
        info.width = 64;
        info.height = 64;
        info.source_width = 64;
        info.source_height = 64;
        info.framerate = 30;
        info.bitrate = 100000;
        info.encoder = "annotation probe";
        server->announce(info);
    });

    chast::QuicClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = port;
    client_config.idle_timeout_ms = 3000;
    client_config.pinned_fingerprint = pin;
    std::unique_ptr<chast::QuicSession> client =
        chast::QuicSession::create_client(client_config, &error);
    if (!client) {
        *detail = "client: " + error;
        serving.join();
        return false;
    }
    if (chast::Error connected = client->connect(std::chrono::seconds(5)); !connected.ok()) {
        *detail = "connect: " + connected.to_string();
        serving.join();
        return false;
    }
    chast::ServerInfo info;
    if (chast::Error handshaken =
            client->handshake(info, std::chrono::seconds(5), chast::kDisplayAuto);
        !handshaken.ok()) {
        *detail = "handshake: " + handshaken.to_string();
        serving.join();
        return false;
    }
    if (info.input_enabled) {
        *detail = "the annotation probe unexpectedly enabled input";
        serving.join();
        return false;
    }

    const std::vector<chast::AnnotationMessage> messages = {
        {chast::AnnotationAction::Begin, 41, {{-320, -180}}},
        {chast::AnnotationAction::Move, 41, {{-300, -160}, {-280, -140}}},
        {chast::AnnotationAction::End, 41, {{-280, -140}}},
        {chast::AnnotationAction::Undo, 41, {}},
        {chast::AnnotationAction::Clear, 0, {}},
    };
    for (size_t i = 0; i < messages.size(); ++i) {
        if (chast::Error sent = client->request_annotation(messages[i]); !sent.ok()) {
            *detail = "annotation " + std::to_string(i) + ": " + sent.to_string();
            serving.join();
            return false;
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (server->annotations_received() < messages.size() &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (server->annotations_received() != messages.size()) {
        *detail = "received " + std::to_string(server->annotations_received()) +
                  " annotation messages, expected " + std::to_string(messages.size());
        serving.join();
        return false;
    }
    for (size_t i = 0; i < messages.size(); ++i) {
        chast::AnnotationMessage received;
        if (!server->take_annotation(received)) {
            *detail = "annotation " + std::to_string(i) + " was not queued";
            serving.join();
            return false;
        }
        const chast::AnnotationMessage& expected = messages[i];
        if (received.action != expected.action || received.stroke_id != expected.stroke_id ||
            received.points.size() != expected.points.size()) {
            *detail = "annotation " + std::to_string(i) + " did not preserve its header";
            serving.join();
            return false;
        }
        for (size_t point = 0; point < expected.points.size(); ++point) {
            if (received.points[point].x != expected.points[point].x ||
                received.points[point].y != expected.points[point].y) {
                *detail = "annotation " + std::to_string(i) + " point " +
                          std::to_string(point) + " changed in transit";
                serving.join();
                return false;
            }
        }
    }
    serving.join();
    return true;
}

BOOL CALLBACK collect_annotation_window(HWND window, LPARAM context) {
    DWORD process_id = 0;
    GetWindowThreadProcessId(window, &process_id);
    if (process_id != GetCurrentProcessId()) {
        return TRUE;
    }
    wchar_t class_name[64]{};
    if (GetClassNameW(window, class_name, static_cast<int>(std::size(class_name))) == 0 ||
        std::wstring(class_name) != L"chast_annotation_overlay") {
        return TRUE;
    }
    reinterpret_cast<std::vector<HWND>*>(context)->push_back(window);
    return TRUE;
}

void collect_annotation_windows(std::vector<HWND>* windows) {
    windows->clear();
    EnumWindows(&collect_annotation_window, reinterpret_cast<LPARAM>(windows));
}

BOOL CALLBACK collect_annotation_monitor(HMONITOR monitor_handle, HDC, LPRECT, LPARAM context) {
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor_handle, &info) != FALSE) {
        reinterpret_cast<std::vector<RECT>*>(context)->push_back(info.rcMonitor);
    }
    return TRUE;
}

std::vector<RECT> annotation_monitor_rects() {
    std::vector<RECT> monitors;
    EnumDisplayMonitors(nullptr, nullptr, &collect_annotation_monitor,
                        reinterpret_cast<LPARAM>(&monitors));
    return monitors;
}

bool same_rect(const RECT& left, const RECT& right) {
    return left.left == right.left && left.top == right.top && left.right == right.right &&
           left.bottom == right.bottom;
}

void sort_rects(std::vector<RECT>* rects) {
    std::sort(rects->begin(), rects->end(), [](const RECT& left, const RECT& right) {
        if (left.left != right.left) {
            return left.left < right.left;
        }
        if (left.top != right.top) {
            return left.top < right.top;
        }
        if (left.right != right.right) {
            return left.right < right.right;
        }
        return left.bottom < right.bottom;
    });
}

bool wait_for_annotation_windows(bool visible, std::vector<HWND>* windows,
                                 std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do {
        collect_annotation_windows(windows);
        if (!windows->empty()) {
            bool state_matches = true;
            for (HWND window : *windows) {
                if (!IsWindow(window) || (IsWindowVisible(window) != FALSE) != visible) {
                    state_matches = false;
                    break;
                }
            }
            if (state_matches) {
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } while (std::chrono::steady_clock::now() < deadline);
    collect_annotation_windows(windows);
    return false;
}

bool capture_screen_patch(const RECT& rect, std::vector<uint8_t>* pixels, std::string* error) {
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    if (width <= 0 || height <= 0) {
        *error = "invalid screen patch extent";
        return false;
    }
    HDC screen = GetDC(nullptr);
    if (screen == nullptr) {
        *error = "GetDC returned no desktop surface";
        return false;
    }
    HDC memory = CreateCompatibleDC(screen);
    if (memory == nullptr) {
        ReleaseDC(nullptr, screen);
        *error = "CreateCompatibleDC failed";
        return false;
    }
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bitmap == nullptr || bits == nullptr) {
        if (bitmap != nullptr) {
            DeleteObject(bitmap);
        }
        DeleteDC(memory);
        ReleaseDC(nullptr, screen);
        *error = "CreateDIBSection failed";
        return false;
    }
    HGDIOBJ previous = SelectObject(memory, bitmap);
    const BOOL copied = BitBlt(memory, 0, 0, width, height, screen, rect.left, rect.top,
                               SRCCOPY | CAPTUREBLT);
    GdiFlush();
    if (previous != nullptr) {
        SelectObject(memory, previous);
    }
    if (copied != FALSE) {
        const size_t bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
        const auto* source = static_cast<const uint8_t*>(bits);
        pixels->assign(source, source + bytes);
    }
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    if (copied == FALSE) {
        *error = "BitBlt could not read the desktop";
        return false;
    }
    return true;
}

size_t changed_screen_pixels(const std::vector<uint8_t>& before,
                             const std::vector<uint8_t>& after) {
    if (before.size() != after.size() || before.size() % 4 != 0) {
        return 0;
    }
    size_t changed = 0;
    for (size_t offset = 0; offset < before.size(); offset += 4) {
        const int blue = std::abs(static_cast<int>(before[offset]) - after[offset]);
        const int green = std::abs(static_cast<int>(before[offset + 1]) - after[offset + 1]);
        const int red = std::abs(static_cast<int>(before[offset + 2]) - after[offset + 2]);
        if (blue + green + red >= 24) {
            ++changed;
        }
    }
    return changed;
}

// Unlike annotation_roundtrip_works, this check goes through the production
// HostServer. It therefore proves the per-monitor Win32 overlay is really
// created, rendered, made click-through and hidden, then destroyed with the
// session rather than merely proving that messages crossed QUIC.
bool annotation_overlay_works(uint16_t port, std::string* detail) {
    std::vector<HWND> existing;
    collect_annotation_windows(&existing);
    if (!existing.empty()) {
        *detail = "an annotation overlay already exists before the probe starts";
        return false;
    }

    std::unique_ptr<chast::HostServer> server;
    std::unique_ptr<chast::QuicSession> client;
    std::vector<HWND> planes;
    auto cleanup = [&] {
        client.reset();
        if (server) {
            server->stop();
        }
    };
    auto fail = [&](std::string message) {
        cleanup();
        *detail = std::move(message);
        return false;
    };

    chast::HostServerConfig config;
    config.settings.bind_address = "127.0.0.1";
    config.settings.port = port;
    config.settings.carrier = false;
    config.settings.max_viewers = 1;
    config.settings.allow_input = false;
    config.settings.allow_clipboard = false;
    config.settings.allow_audio = false;
    config.settings.allow_microphone = false;
    config.settings.allow_file_transfer = false;
    config.settings.allow_port_forward = false;
    config.settings.allow_terminal = false;
    config.settings.allow_camera = false;
    config.settings.token_auth = true;
    config.settings.access_token = "chast-annotation-overlay-probe";
    config.settings.token_mode = chast::HostTokenMode::OneTime;
    config.settings.codec = chast::VideoCodec::H264;
    config.settings.framerate = 30;
    config.settings.bitrate_kbps = 1000;
    config.serve_once = true;
    config.run_seconds = 8.0;
    config.first_client_timeout_ms = 10000;
    config.finish_timeout_ms = 5000;
    config.adaptive_bitrate = false;
    config.adaptive_fps = false;
    std::string error;
    server = chast::HostServer::create(std::move(config), &error);
    if (!server) {
        *detail = "annotation host: " + error;
        return false;
    }
    const std::string pin = server->status().fingerprint;
    server->start();

    chast::QuicClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = port;
    client_config.idle_timeout_ms = 10000;
    client_config.pinned_fingerprint = pin;
    client_config.access_token = "chast-annotation-overlay-probe";
    client_config.requested_permissions = 0;
    client = chast::QuicSession::create_client(client_config, &error);
    if (!client) {
        return fail("annotation client: " + error);
    }
    if (chast::Error connected = client->connect(std::chrono::seconds(10)); !connected.ok()) {
        return fail("annotation connect: " + connected.to_string());
    }
    chast::ServerInfo info;
    if (chast::Error handshaken =
            client->handshake(info, std::chrono::seconds(10), chast::kDisplayAuto);
        !handshaken.ok()) {
        return fail("annotation handshake: " + handshaken.to_string());
    }
    if (info.input_enabled) {
        return fail("the annotation host unexpectedly enabled input permission");
    }

    std::vector<RECT> monitors = annotation_monitor_rects();
    if (monitors.empty()) {
        return fail("no monitor was reported for overlay placement");
    }
    sort_rects(&monitors);
    const RECT primary = monitors.front();
    const int monitor_width =
        static_cast<int>(primary.right - primary.left);
    const int monitor_height =
        static_cast<int>(primary.bottom - primary.top);
    const int patch_width = (std::min)(320, monitor_width - 40);
    const int patch_height = (std::min)(180, monitor_height - 40);
    if (patch_width < 80 || patch_height < 80) {
        return fail("the primary monitor is too small for the pixel probe");
    }
    RECT patch{primary.left + (primary.right - primary.left - patch_width) / 2,
               primary.top + (primary.bottom - primary.top - patch_height) / 2, 0, 0};
    patch.right = patch.left + patch_width;
    patch.bottom = patch.top + patch_height;
    std::vector<uint8_t> before;
    if (!capture_screen_patch(patch, &before, &error)) {
        return fail("baseline screenshot: " + error);
    }

    std::vector<chast::AnnotationPoint> path;
    constexpr uint32_t stroke_id = 0x43484153;
    constexpr int rows = 12;
    for (int row = 0; row < rows; ++row) {
        const int y = patch.top + 20 + row * ((patch_height - 40) / (rows - 1));
        const int first_x = patch.left + 20;
        const int last_x = patch.right - 20;
        if ((row & 1) == 0) {
            path.push_back({first_x, y});
            path.push_back({last_x, y});
        } else {
            path.push_back({last_x, y});
            path.push_back({first_x, y});
        }
    }
    chast::AnnotationMessage begin;
    begin.action = chast::AnnotationAction::Begin;
    begin.stroke_id = stroke_id;
    begin.points.push_back(path.front());
    chast::AnnotationMessage move;
    move.action = chast::AnnotationAction::Move;
    move.stroke_id = stroke_id;
    move.points.assign(path.begin() + 1, path.end());
    chast::AnnotationMessage end;
    end.action = chast::AnnotationAction::End;
    end.stroke_id = stroke_id;
    end.points.push_back(path.back());
    for (const chast::AnnotationMessage& message : {begin, move, end}) {
        if (chast::Error sent = client->request_annotation(message); !sent.ok()) {
            return fail("annotation draw: " + sent.to_string());
        }
    }

    if (!wait_for_annotation_windows(true, &planes, std::chrono::seconds(8))) {
        collect_annotation_windows(&planes);
        return fail("HostServer did not show " + std::to_string(monitors.size()) +
                    " annotation plane(s); saw " + std::to_string(planes.size()));
    }
    if (planes.size() != monitors.size()) {
        return fail("HostServer created " + std::to_string(planes.size()) +
                    " overlays for " + std::to_string(monitors.size()) + " monitor(s)");
    }
    std::vector<RECT> plane_rects;
    for (HWND window : planes) {
        const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
        const LONG_PTR ex_style = GetWindowLongPtrW(window, GWL_EXSTYLE);
        const LONG_PTR required = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
                                  WS_EX_TRANSPARENT | WS_EX_LAYERED;
        if ((style & WS_POPUP) == 0 || (ex_style & required) != required) {
            return fail("annotation plane lacks popup/no-activate/click-through/layered style");
        }
        DWORD affinity = WDA_NONE;
        if (!GetWindowDisplayAffinity(window, &affinity) ||
            affinity != WDA_EXCLUDEFROMCAPTURE) {
            return fail("annotation plane is not excluded from screen capture");
        }
        RECT rect{};
        if (GetWindowRect(window, &rect) == FALSE) {
            return fail("GetWindowRect failed for an annotation plane");
        }
        plane_rects.push_back(rect);
        const LRESULT hit = SendMessageW(window, WM_NCHITTEST, 0,
                                        MAKELPARAM((rect.left + rect.right) / 2,
                                                   (rect.top + rect.bottom) / 2));
        if (hit != HTTRANSPARENT) {
            return fail("annotation plane did not answer WM_NCHITTEST as transparent");
        }
    }
    sort_rects(&plane_rects);
    for (size_t i = 0; i < monitors.size(); ++i) {
        if (!same_rect(monitors[i], plane_rects[i])) {
            return fail("annotation plane bounds do not match monitor " + std::to_string(i));
        }
    }

    // The plane is excluded from capture, so a desktop screenshot can only
    // prove the ink is absent. Read the composed surface back through
    // WM_PRINTCLIENT to prove the stroke was actually rendered.
    HWND ink_plane = nullptr;
    RECT ink_plane_rect{};
    const int probe_x = (patch.left + patch.right) / 2;
    const int probe_y = (patch.top + patch.bottom) / 2;
    for (HWND window : planes) {
        RECT candidate{};
        if (GetWindowRect(window, &candidate) == FALSE) {
            return fail("GetWindowRect failed for an annotation plane");
        }
        if (probe_x >= candidate.left && probe_x < candidate.right && probe_y >= candidate.top &&
            probe_y < candidate.bottom) {
            ink_plane = window;
            ink_plane_rect = candidate;
            break;
        }
    }
    if (ink_plane == nullptr) {
        return fail("no annotation plane covers the probe patch");
    }
    auto surface_ink = [&](size_t* ink, std::string* why) {
        HDC dc = CreateCompatibleDC(nullptr);
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = patch_width;
        info.bmiHeader.biHeight = -patch_height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (dc == nullptr || bitmap == nullptr || bits == nullptr) {
            if (bitmap != nullptr) {
                DeleteObject(bitmap);
            }
            if (dc != nullptr) {
                DeleteDC(dc);
            }
            *why = "allocation failed";
            return false;
        }
        const HGDIOBJ previous = SelectObject(dc, bitmap);
        // WM_PRINTCLIENT copies the plane at its own origin; shift the
        // destination viewport so the patch lands at pixel (0, 0).
        SetViewportOrgEx(dc, ink_plane_rect.left - patch.left, ink_plane_rect.top - patch.top,
                         nullptr);
        SendMessageW(ink_plane, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT);
        GdiFlush();
        const auto* pixels = static_cast<const uint8_t*>(bits);
        size_t count = 0;
        const size_t total = static_cast<size_t>(patch_width) * patch_height;
        for (size_t i = 0; i < total; ++i) {
            const uint8_t* pixel = pixels + i * 4;
            if (static_cast<int>(pixel[0]) + static_cast<int>(pixel[1]) +
                    static_cast<int>(pixel[2]) >= 24) {
                ++count;
            }
        }
        SelectObject(dc, previous);
        DeleteObject(bitmap);
        DeleteDC(dc);
        *ink = count;
        return true;
    };
    size_t ink_pixels = 0;
    std::string readback_error;
    if (!surface_ink(&ink_pixels, &readback_error)) {
        return fail("annotation surface readback: " + readback_error);
    }
    if (ink_pixels < 1000) {
        return fail("the annotation plane rendered only " + std::to_string(ink_pixels) +
                    " ink pixels");
    }

    std::vector<uint8_t> after;
    if (!capture_screen_patch(patch, &after, &error)) {
        return fail("annotation screenshot: " + error);
    }
    // WDA_EXCLUDEFROMCAPTURE must keep the ink out of capture. The ordinary
    // desktop under the overlay should therefore remain unchanged.
    const size_t changed = changed_screen_pixels(before, after);
    if (changed > 64) {
        return fail("capture exclusion leaked the annotation into " +
                    std::to_string(changed) + " screen pixels");
    }

    chast::AnnotationMessage clear;
    clear.action = chast::AnnotationAction::Clear;
    if (chast::Error sent = client->request_annotation(clear); !sent.ok()) {
        return fail("annotation clear: " + sent.to_string());
    }
    if (!wait_for_annotation_windows(false, &planes, std::chrono::seconds(5))) {
        return fail("the annotation plane stayed visible after Clear");
    }
    size_t cleared_pixels = 0;
    if (!surface_ink(&cleared_pixels, &readback_error)) {
        return fail("annotation surface readback after Clear: " + readback_error);
    }
    if (cleared_pixels != 0) {
        return fail("Clear left " + std::to_string(cleared_pixels) +
                    " ink pixels on the plane surface");
    }

    client.reset();
    server->stop();
    for (HWND window : planes) {
        if (IsWindow(window)) {
            return fail("an annotation plane survived its HostServer session");
        }
    }
    std::vector<HWND> remaining;
    collect_annotation_windows(&remaining);
    if (!remaining.empty()) {
        return fail("annotation windows remain after the HostServer stopped");
    }
    return true;
}

// A server with the audio gate closed must announce it closed, refuse to send
// audio and never open the stream.
bool audio_gate_works(uint16_t port, std::string* detail) {
    chast::QuicServerConfig server_config;
    server_config.bind_address = "127.0.0.1";
    server_config.port = port;
    server_config.idle_timeout_ms = 3000;
    server_config.allow_audio = false;
    std::string error;
    std::unique_ptr<chast::QuicSession> server =
        chast::QuicSession::create_server(server_config, &error);
    if (!server) {
        *detail = "server: " + error;
        return false;
    }
    const std::string pin = server->server_fingerprint();
    std::thread serving([&] {
        if (!server->wait_for_client(std::chrono::seconds(5)).ok()) {
            return;
        }
        chast::ServerInfo info;
        info.width = 64;
        info.height = 64;
        info.source_width = 64;
        info.source_height = 64;
        info.framerate = 30;
        info.bitrate = 100000;
        info.encoder = "audio probe";
        // The caller asks for audio; the session's gate must still turn it off.
        info.audio.enabled = true;
        info.audio.bitrate = 160000;
        server->announce(info);
    });

    chast::QuicClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = port;
    client_config.idle_timeout_ms = 3000;
    client_config.pinned_fingerprint = pin;
    std::unique_ptr<chast::QuicSession> client =
        chast::QuicSession::create_client(client_config, &error);
    if (!client) {
        *detail = "client: " + error;
        serving.join();
        return false;
    }
    if (chast::Error connected = client->connect(std::chrono::seconds(5)); !connected.ok()) {
        *detail = "connect: " + connected.to_string();
        serving.join();
        return false;
    }
    chast::ServerInfo info;
    if (chast::Error handshaken =
            client->handshake(info, std::chrono::seconds(5), chast::kDisplayAuto);
        !handshaken.ok()) {
        *detail = "handshake: " + handshaken.to_string();
        serving.join();
        return false;
    }
    if (info.audio.enabled) {
        *detail = "HelloAck announced audio despite the closed gate";
        serving.join();
        return false;
    }
    const uint8_t silence[16] = {};
    chast::AudioHeader header;
    header.sample_rate = 48000;
    header.channels = 2;
    header.frame_samples = 1024;
    if (server->send_audio(header, silence, sizeof(silence)).status() !=
        chast::Status::InvalidCall) {
        *detail = "the closed server accepted its own audio send";
        serving.join();
        return false;
    }
    // No audio stream was opened, so the client must time out rather than see
    // data or a FIN.
    chast::AudioHeader received_header;
    std::vector<uint8_t> received_payload;
    if (client->receive_audio(received_header, received_payload,
                              std::chrono::milliseconds(150))
            .status() != chast::Status::WaitTimeout) {
        *detail = "the client saw audio data or a FIN from a closed gate";
        serving.join();
        return false;
    }
    serving.join();
    return true;
}

struct ProbePasswordHandshake {
    bool ok = false;
    chast::Status status = chast::Status::Ok;
    std::optional<chast::AccessDenial> denial;
    std::string error;
};

ProbePasswordHandshake probe_password(uint16_t port, const std::string& pin,
                                      const std::string& password,
                                      std::chrono::milliseconds timeout,
                                      const std::string& totp = {},
                                      const chast::DeviceIdentity* identity = nullptr,
                                      bool trust_device = false) {
    ProbePasswordHandshake result;
    chast::QuicClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = port;
    client_config.idle_timeout_ms = 3000;
    client_config.pinned_fingerprint = pin;
    client_config.password = password;
    client_config.totp = totp;
    client_config.device_identity = identity;
    client_config.trust_device = trust_device;
    std::string error;
    std::unique_ptr<chast::QuicSession> client =
        chast::QuicSession::create_client(client_config, &error);
    if (!client) {
        result.error = "client: " + error;
        return result;
    }
    if (chast::Error connected = client->connect(std::chrono::seconds(5)); !connected.ok()) {
        result.status = connected.status();
        result.error = connected.to_string();
        return result;
    }
    chast::ServerInfo info;
    const chast::Error handshaken = client->handshake(info, timeout, chast::kDisplayAuto);
    result.ok = handshaken.ok();
    result.status = handshaken.status();
    result.denial = client->denial();
    result.error = handshaken.to_string();
    return result;
}

// A transport listener whose Hello gate runs the real HostSecurity policy, so
// the probes below exercise signatures, TOTP and lockout across the wire.
struct PolicyServer {
    std::shared_ptr<chast::HostSecurity> security;
    std::unique_ptr<chast::QuicSession> session;
};

std::unique_ptr<PolicyServer> create_policy_server(uint16_t port,
                                                   chast::HostSecurity::Config policy,
                                                   std::atomic<bool>* trusted_device_used,
                                                   std::string* error) {
    auto server = std::make_unique<PolicyServer>();
    server->security = std::make_shared<chast::HostSecurity>(std::move(policy));
    chast::QuicServerConfig quic;
    quic.bind_address = "127.0.0.1";
    quic.port = port;
    quic.idle_timeout_ms = 3000;
    quic.authenticate = [state = server->security,
                         trusted_device_used](const chast::ClientRequest& request) {
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        const chast::HostSecurity::Result result =
            state->evaluate(request.hello, request.peer_address, now);
        chast::ClientAuthResult auth;
        auth.permissions = result.permissions;
        if (result.decision == chast::HostSecurity::Decision::Allow) {
            state->note_connected(result, now);
            if (trusted_device_used && result.via_trusted_device) {
                trusted_device_used->store(true);
            }
            auth.action = chast::ClientAuthAction::Allow;
        } else {
            auth.action = chast::ClientAuthAction::Deny;
            auth.denial = result.denial;
            auth.reason = result.reason;
        }
        return auth;
    };
    server->session = chast::QuicSession::create_server(quic, error);
    if (!server->session) {
        return nullptr;
    }
    // Signed Hellos bind to the certificate this listener presents.
    chast::HostSecurity::Config bound = server->security->config();
    bound.host_fingerprint = server->session->server_fingerprint();
    server->security->set_config(std::move(bound));
    return server;
}

void announce_probe_stream(chast::QuicSession& session, const char* encoder) {
    chast::ServerInfo info;
    info.width = 64;
    info.height = 64;
    info.source_width = 64;
    info.source_height = 64;
    info.framerate = 30;
    info.bitrate = 100000;
    info.encoder = encoder;
    session.announce(info);
}

std::thread serve_policy_client(PolicyServer& server, const char* encoder,
                                std::chrono::milliseconds timeout,
                                std::atomic<bool>* admitted = nullptr) {
    return std::thread([&server, encoder, timeout, admitted] {
        if (!server.session->wait_for_client(timeout).ok()) {
            return;
        }
        if (admitted) {
            admitted->store(true);
        }
        announce_probe_stream(*server.session, encoder);
    });
}

bool wait_host_listening(chast::HostServer& server, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (server.status().state == chast::HostState::Listening) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

std::unique_ptr<chast::HostServer> start_probe_host(
    uint16_t port, const std::function<void(chast::HostSettings&)>& setup, std::string* error,
    uint32_t auto_disconnect_ms = 0) {
    chast::HostServerConfig host;
    host.settings.bind_address = "127.0.0.1";
    host.settings.port = port;
    host.settings.auth_mode = chast::HostAuthMode::Password;
    host.settings.password_hash = chast::hash_password("open-sesame");
    host.serve_once = true;
    host.auto_disconnect_ms = auto_disconnect_ms;
    setup(host.settings);
    std::unique_ptr<chast::HostServer> server =
        chast::HostServer::create(std::move(host), error);
    if (!server) {
        return nullptr;
    }
    server->start();
    if (!wait_host_listening(*server, std::chrono::seconds(5))) {
        *error = "the host did not start listening";
        server->stop();
        return nullptr;
    }
    return server;
}

// A host whose microphone gate is closed must not announce the grant, must
// refuse the viewer's CMIC open with PermissionDenied, and must keep streaming
// video afterwards. Real capture is used for the video half, so a rejected
// microphone cannot be mistaken for a broken stream.
bool microphone_gate_works(uint16_t port, std::string* detail) {
    std::string error;
    std::unique_ptr<chast::HostServer> host = start_probe_host(
        port, [](chast::HostSettings&) {}, &error);
    if (!host) {
        *detail = "microphone-disabled host: " + error;
        return false;
    }
    chast::QuicClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = port;
    client_config.idle_timeout_ms = 5000;
    client_config.pinned_fingerprint = host->status().fingerprint;
    client_config.password = "open-sesame";
    std::unique_ptr<chast::QuicSession> client =
        chast::QuicSession::create_client(client_config, &error);
    if (!client) {
        *detail = "client: " + error;
        host->stop();
        return false;
    }
    chast::ServerInfo info;
    chast::Error connected = client->connect(std::chrono::seconds(10));
    chast::Error handshaken =
        connected.ok() ? client->handshake(info, std::chrono::seconds(10),
                                           chast::kDisplayAuto)
                       : connected;
    if (!handshaken.ok()) {
        *detail = "the viewer did not connect: " + handshaken.to_string();
        client.reset();
        host->stop();
        return false;
    }
    if (info.microphone_enabled) {
        *detail = "HelloAck granted the microphone despite the closed gate";
        client.reset();
        host->stop();
        return false;
    }
    std::unique_ptr<chast::IMicrophoneCapture> capture =
        make_synthetic_microphone_capture(&error);
    if (!capture) {
        *detail = "synthetic microphone: " + error;
        client.reset();
        host->stop();
        return false;
    }
    const chast::Error opened = client->start_microphone(capture->info());
    if (opened.status() != chast::Status::PermissionDenied) {
        *detail = "the viewer opened CMIC without permission: " + opened.to_string();
        client.reset();
        host->stop();
        return false;
    }
    // The refusal must not have disturbed the video stream.
    chast::FrameHeader header;
    std::vector<uint8_t> payload;
    const chast::Error received =
        client->receive_frame(header, payload, std::chrono::seconds(10));
    const bool frame_ok =
        received.ok() && !payload.empty() && payload.size() == header.payload_size &&
        chast::crc32(payload.data(), payload.size()) == header.payload_crc32;
    client.reset();
    host->stop();
    if (!frame_ok) {
        *detail = "video did not survive the refused microphone: " +
                  (received.ok() ? std::string("frame payload did not verify")
                                 : received.to_string());
        return false;
    }
    return true;
}

// A host whose privacy gate is closed must not announce the permission, must
// refuse the viewer's request with PermissionDenied before anything reaches
// the wire, and must keep streaming video afterwards. Real capture is used so
// the closed gate cannot be mistaken for a broken stream.
bool privacy_gate_works(uint16_t port, std::string* detail) {
    std::string error;
    std::unique_ptr<chast::HostServer> host = start_probe_host(
        port, [](chast::HostSettings&) {}, &error);
    if (!host) {
        *detail = "privacy-disabled host: " + error;
        return false;
    }
    chast::QuicClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = port;
    client_config.idle_timeout_ms = 5000;
    client_config.pinned_fingerprint = host->status().fingerprint;
    client_config.password = "open-sesame";
    std::unique_ptr<chast::QuicSession> client =
        chast::QuicSession::create_client(client_config, &error);
    if (!client) {
        *detail = "client: " + error;
        host->stop();
        return false;
    }
    chast::ServerInfo info;
    chast::Error connected = client->connect(std::chrono::seconds(10));
    chast::Error handshaken =
        connected.ok() ? client->handshake(info, std::chrono::seconds(10),
                                           chast::kDisplayAuto)
                       : connected;
    if (!handshaken.ok()) {
        *detail = "the viewer did not connect: " + handshaken.to_string();
        client.reset();
        host->stop();
        return false;
    }
    if (info.privacy_mode_enabled) {
        *detail = "HelloAck granted privacy mode despite the closed gate";
        client.reset();
        host->stop();
        return false;
    }
    const chast::Error requested = client->set_privacy_mode(true);
    if (requested.status() != chast::Status::PermissionDenied) {
        *detail = "the viewer requested privacy mode without permission: " +
                  requested.to_string();
        client.reset();
        host->stop();
        return false;
    }
    // The refusal must not have disturbed the video stream.
    chast::FrameHeader header;
    std::vector<uint8_t> payload;
    const chast::Error received =
        client->receive_frame(header, payload, std::chrono::seconds(10));
    const bool frame_ok =
        received.ok() && !payload.empty() && payload.size() == header.payload_size &&
        chast::crc32(payload.data(), payload.size()) == header.payload_crc32;
    client.reset();
    host->stop();
    if (!frame_ok) {
        *detail = "video did not survive the refused privacy mode: " +
                  (received.ok() ? std::string("frame payload did not verify")
                                 : received.to_string());
        return false;
    }
    return true;
}

// A host without a test callback, running outside service mode, cannot reach
// the secure desktop. It must still answer Unsupported so the viewer gets
// feedback instead of a timeout, and the stream must keep running.
bool sas_unsupported_works(uint16_t port, std::string* detail) {
    std::string error;
    std::unique_ptr<chast::HostServer> host = start_probe_host(
        port, [](chast::HostSettings& settings) { settings.allow_input = true; }, &error);
    if (!host) {
        *detail = "SAS-unsupported host: " + error;
        return false;
    }
    chast::QuicClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = port;
    client_config.idle_timeout_ms = 5000;
    client_config.pinned_fingerprint = host->status().fingerprint;
    client_config.password = "open-sesame";
    std::unique_ptr<chast::QuicSession> client =
        chast::QuicSession::create_client(client_config, &error);
    if (!client) {
        *detail = "client: " + error;
        host->stop();
        return false;
    }
    chast::ServerInfo info;
    chast::Error connected = client->connect(std::chrono::seconds(10));
    chast::Error handshaken =
        connected.ok() ? client->handshake(info, std::chrono::seconds(10),
                                           chast::kDisplayAuto)
                       : connected;
    if (!handshaken.ok()) {
        *detail = "the viewer did not connect: " + handshaken.to_string();
        client.reset();
        host->stop();
        return false;
    }
    if (!info.input_enabled) {
        *detail = "the probe host did not grant input";
        client.reset();
        host->stop();
        return false;
    }
    // Wait for the stream before asking, like a real viewer: the host only
    // drains control requests from its running session loop.
    chast::FrameHeader first_header;
    std::vector<uint8_t> first_payload;
    const chast::Error first_frame =
        client->receive_frame(first_header, first_payload, std::chrono::seconds(10));
    if (!first_frame.ok() || first_payload.empty()) {
        const chast::HostStatus probe_status = host->status();
        *detail = "the probe host did not start streaming: " +
                  (first_frame.ok() ? std::string("empty frame")
                                    : first_frame.to_string()) +
                  " (host state " +
                  std::to_string(static_cast<int>(probe_status.state)) + ", error " +
                  (probe_status.error.empty() ? std::string("none")
                                              : probe_status.error) +
                  ")";
        client.reset();
        host->stop();
        return false;
    }
    const chast::Error requested = client->request_sas();
    if (!requested.ok()) {
        *detail = "the viewer could not ask for SAS: " + requested.to_string();
        client.reset();
        host->stop();
        return false;
    }
    chast::SasCode code = chast::SasCode::Ok;
    std::string reason;
    bool answered = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (client->take_sas_result(code, reason)) {
            answered = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // The host publishes its stats on its own cadence, so give the counters a
    // moment to catch up with the answer that already arrived.
    uint64_t failures = host->status().stats.sas_failures;
    const auto count_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (failures != 1 && std::chrono::steady_clock::now() < count_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        failures = host->status().stats.sas_failures;
    }
    if (!answered) {
        const chast::HostStatus probe_status = host->status();
        *detail = "the host never answered the SAS request (requests " +
                  std::to_string(probe_status.stats.sas_requests) + ", failures " +
                  std::to_string(probe_status.stats.sas_failures) + ", error " +
                  (probe_status.error.empty() ? std::string("none")
                                              : probe_status.error) +
                  ")";
        client.reset();
        host->stop();
        return false;
    }
    if (code != chast::SasCode::Unsupported) {
        *detail = "a host without the secure-desktop path answered code " +
                  std::to_string(static_cast<unsigned>(code)) +
                  (reason.empty() ? std::string() : ": " + reason);
        client.reset();
        host->stop();
        return false;
    }
    if (reason.empty()) {
        *detail = "the host did not say why SAS is unsupported";
        client.reset();
        host->stop();
        return false;
    }
    if (failures != 1) {
        *detail = "the host counted " + std::to_string(failures) +
                  " SAS failure(s), want 1";
        client.reset();
        host->stop();
        return false;
    }
    chast::FrameHeader header;
    std::vector<uint8_t> payload;
    const chast::Error received =
        client->receive_frame(header, payload, std::chrono::seconds(10));
    const bool frame_ok =
        received.ok() && !payload.empty() && payload.size() == header.payload_size &&
        chast::crc32(payload.data(), payload.size()) == header.payload_crc32;
    client.reset();
    host->stop();
    if (!frame_ok) {
        *detail = "video did not survive the unsupported SAS answer: " +
                  (received.ok() ? std::string("frame payload did not verify")
                                 : received.to_string());
        return false;
    }
    return true;
}

// Two-factor and trusted devices through the host settings and policy, then
// lockout and the allow-list. The trusted device is remembered by a real
// connection and skips only the second factor: the password is still checked.
bool secure_auth_wiring_works(uint16_t port, std::string* detail) {
    const std::string password = "open-sesame";
    const char* const kTotpSecret = "JBSWY3DPEHPK3PXP";
    std::vector<uint8_t> totp_key;
    if (!chast::parse_totp_secret(kTotpSecret, totp_key)) {
        *detail = "the probe's TOTP secret is not base32";
        return false;
    }
    auto totp_now = [&totp_key] {
        char code[8]{};
        std::snprintf(code, sizeof(code), "%06u",
                      chast::totp_code(totp_key, static_cast<uint64_t>(std::time(nullptr))));
        return std::string(code);
    };
    auto wrong_totp = [&totp_key] {
        char code[8]{};
        std::snprintf(code, sizeof(code), "%06u",
                      chast::totp_code(totp_key, static_cast<uint64_t>(std::time(nullptr))));
        std::string wrong = code;
        wrong.back() = wrong.back() == '0' ? '1' : '0';
        return wrong;
    };

    std::string identity_error;
    std::unique_ptr<chast::DeviceIdentity> identity =
        chast::DeviceIdentity::generate(&identity_error);
    std::unique_ptr<chast::DeviceIdentity> unknown =
        chast::DeviceIdentity::generate(&identity_error);
    if (!identity || !unknown) {
        *detail = "device identity: " + identity_error;
        return false;
    }

    const uint16_t totp_port = static_cast<uint16_t>(port + 1);
    const uint16_t trust_port = static_cast<uint16_t>(port + 2);
    const uint16_t trusted_port = static_cast<uint16_t>(port + 3);
    const uint16_t lockout_port = static_cast<uint16_t>(port + 4);
    const uint16_t allow_port = static_cast<uint16_t>(port + 5);

    // The host's settings -> policy -> Hello path asks for the code.
    {
        std::string error;
        std::unique_ptr<chast::HostServer> server = start_probe_host(
            port, [&](chast::HostSettings& settings) { settings.totp_secret = kTotpSecret; },
            &error);
        if (!server) {
            *detail = "two-factor host: " + error;
            return false;
        }
        const ProbePasswordHandshake refused = probe_password(
            port, server->status().fingerprint, password, std::chrono::seconds(5));
        server->stop();
        if (refused.status != chast::Status::PermissionDenied ||
            refused.denial != chast::AccessDenial::TwoFactorRequired ||
            refused.error.find("two-factor") == std::string::npos) {
            *detail = "the host did not ask for a two-factor code: " + refused.error;
            return false;
        }
    }

    {
        std::string error;
        std::unique_ptr<chast::HostServer> server = start_probe_host(
            totp_port, [&](chast::HostSettings& settings) { settings.totp_secret = kTotpSecret; },
            &error);
        if (!server) {
            *detail = "two-factor host: " + error;
            return false;
        }
        const ProbePasswordHandshake refused =
            probe_password(totp_port, server->status().fingerprint, password,
                           std::chrono::seconds(5), wrong_totp());
        server->stop();
        if (refused.status != chast::Status::PermissionDenied ||
            refused.denial != chast::AccessDenial::WrongTwoFactor) {
            *detail = "a wrong two-factor code was not refused by name: " + refused.error;
            return false;
        }
    }

    // A device proves itself with a signed Hello and asks to be remembered.
    std::vector<chast::TrustedDevice> trusted;
    {
        chast::HostSecurity::Config policy;
        policy.mode = chast::HostAuthMode::Password;
        policy.password_hash = chast::hash_password(password);
        policy.totp_secret = kTotpSecret;
        std::string error;
        std::unique_ptr<PolicyServer> server =
            create_policy_server(trust_port, policy, nullptr, &error);
        if (!server) {
            *detail = "trust server: " + error;
            return false;
        }
        const std::string pin = server->session->server_fingerprint();
        std::atomic<bool> admitted{false};
        std::thread serving =
            serve_policy_client(*server, "trust enrollment", std::chrono::seconds(10), &admitted);
        const ProbePasswordHandshake challenged =
            probe_password(trust_port, pin, password, std::chrono::seconds(5));
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const ProbePasswordHandshake enrolled =
            probe_password(trust_port, pin, password, std::chrono::seconds(8), totp_now(),
                           identity.get(), true);
        serving.join();
        if (challenged.denial != chast::AccessDenial::TwoFactorRequired) {
            *detail = "the code was not demanded before enrollment: " + challenged.error;
            return false;
        }
        if (!enrolled.ok || !admitted.load()) {
            *detail = "the enrolled device did not connect: " + enrolled.error;
            return false;
        }
        trusted = server->security->config().trusted_devices;
        if (trusted.size() != 1 || trusted.front().public_key != identity->public_key()) {
            *detail = "the host did not remember the enrolled device";
            return false;
        }
    }

    // The remembered device signs with the same key and skips the code. A new
    // device is still challenged, and a bad password is never skipped.
    {
        chast::HostSecurity::Config policy;
        policy.mode = chast::HostAuthMode::Password;
        policy.password_hash = chast::hash_password(password);
        policy.totp_secret = kTotpSecret;
        policy.trusted_devices = trusted;
        std::string error;
        std::atomic<bool> trusted_used{false};
        std::unique_ptr<PolicyServer> server =
            create_policy_server(trusted_port, policy, &trusted_used, &error);
        if (!server) {
            *detail = "trusted server: " + error;
            return false;
        }
        const std::string pin = server->session->server_fingerprint();
        std::atomic<bool> admitted{false};
        std::thread serving = serve_policy_client(
            *server, "trusted device", std::chrono::seconds(12), &admitted);
        const ProbePasswordHandshake wrong_password =
            probe_password(trusted_port, pin, "not-the-password", std::chrono::seconds(5), "",
                           identity.get());
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const ProbePasswordHandshake unknown_device =
            probe_password(trusted_port, pin, password, std::chrono::seconds(5), "",
                           unknown.get());
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const ProbePasswordHandshake skipped =
            probe_password(trusted_port, pin, password, std::chrono::seconds(8), "",
                           identity.get());
        serving.join();
        if (wrong_password.denial != chast::AccessDenial::WrongPassword) {
            *detail = "a trusted device skipped the password: " + wrong_password.error;
            return false;
        }
        if (unknown_device.denial != chast::AccessDenial::TwoFactorRequired) {
            *detail = "an unknown device was not challenged for a code: " + unknown_device.error;
            return false;
        }
        if (!skipped.ok || !admitted.load() || !trusted_used.load()) {
            *detail = "the trusted device did not skip the code: " + skipped.error;
            return false;
        }
    }

    // Repeated failures lock the address, including a later correct password.
    {
        chast::HostSecurity::Config policy;
        policy.mode = chast::HostAuthMode::Password;
        policy.password_hash = chast::hash_password(password);
        std::string error;
        std::unique_ptr<PolicyServer> server =
            create_policy_server(lockout_port, policy, nullptr, &error);
        if (!server) {
            *detail = "lockout server: " + error;
            return false;
        }
        const std::string pin = server->session->server_fingerprint();
        std::thread serving =
            serve_policy_client(*server, "lockout", std::chrono::seconds(5));
        bool every_failure_named = true;
        for (int attempt = 0; attempt < 6; ++attempt) {
            const ProbePasswordHandshake refused =
                probe_password(lockout_port, pin, "wrong-" + std::to_string(attempt),
                               std::chrono::seconds(3));
            if (refused.denial != chast::AccessDenial::WrongPassword) {
                *detail = "failure " + std::to_string(attempt + 1) +
                          " was not named as a wrong password: " + refused.error;
                every_failure_named = false;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        const ProbePasswordHandshake locked =
            probe_password(lockout_port, pin, password, std::chrono::seconds(3));
        serving.join();
        if (!every_failure_named) {
            return false;
        }
        if (locked.denial != chast::AccessDenial::LockedOut ||
            locked.error.find("too many failed attempts") == std::string::npos) {
            *detail = "the locked address was not refused by name: " + locked.error;
            return false;
        }
    }

    // The allow-list is checked before any credential.
    {
        std::string error;
        std::unique_ptr<chast::HostServer> server = start_probe_host(
            allow_port,
            [](chast::HostSettings& settings) { settings.ip_whitelist = "10.0.0.0/8"; },
            &error);
        if (!server) {
            *detail = "allow-list host: " + error;
            return false;
        }
        const ProbePasswordHandshake refused =
            probe_password(allow_port, server->status().fingerprint, password,
                           std::chrono::seconds(5));
        server->stop();
        if (refused.status != chast::Status::PermissionDenied ||
            refused.denial != chast::AccessDenial::NotWhitelisted) {
            *detail = "an address outside the allow-list was not refused: " + refused.error;
            return false;
        }
    }
    return true;
}

// The idle timeout, end to end: viewer input keeps a session alive across two
// timeout windows, quiet then closes it without an error, and the off switch
// leaves the same quiet session open.
bool idle_disconnect_works(uint16_t port, std::string* detail) {
    constexpr uint32_t kIdleMs = 2000;
    std::string error;
    std::unique_ptr<chast::HostServer> host = start_probe_host(
        port, [](chast::HostSettings& settings) {
            settings.allow_input = true;
            settings.allow_terminal = true;
        }, &error,
        kIdleMs);
    if (!host) {
        *detail = "idle host: " + error;
        return false;
    }
    chast::QuicClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = port;
    client_config.idle_timeout_ms = 5000;
    client_config.pinned_fingerprint = host->status().fingerprint;
    client_config.password = "open-sesame";
    std::unique_ptr<chast::QuicSession> client =
        chast::QuicSession::create_client(client_config, &error);
    if (!client) {
        *detail = "client: " + error;
        host->stop();
        return false;
    }
    chast::ServerInfo info;
    chast::Error connected = client->connect(std::chrono::seconds(10));
    chast::Error handshaken =
        connected.ok() ? client->handshake(info, std::chrono::seconds(10),
                                           chast::kDisplayAuto)
                       : connected;
    if (!handshaken.ok()) {
        *detail = "the viewer did not connect: " + handshaken.to_string();
        client.reset();
        host->stop();
        return false;
    }
    // Keep interacting across two full timeout windows: each mouse move must
    // reset the timer, or the host would close the session at kIdleMs.
    for (int step = 0; step < 8; ++step) {
        chast::InputEvent event;
        event.kind = chast::InputKind::Mouse;
        event.mouse.action = chast::MouseAction::Move;
        event.mouse.x = step * 10;
        event.mouse.y = step * 10;
        const chast::Error sent = client->send_input(event);
        if (!sent.ok()) {
            *detail = "the host closed an active session: " + sent.to_string();
            client.reset();
            host->stop();
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (host->status().state != chast::HostState::Streaming) {
        *detail = "the host left an interacted session before the viewer went quiet";
        client.reset();
        host->stop();
        return false;
    }
    auto fail_terminal = [&](const std::string& reason) {
        *detail = reason;
        client.reset();
        host->stop();
        return false;
    };
    // Terminal interaction uses CTTY, not the desktop InputEvent queue. Keep
    // typing for two timeout windows without sending any mouse/key events.
    constexpr uint32_t terminal_id = 91;
    if (const chast::Error requested = client->request_terminal(terminal_id, 80, 24);
        !requested.ok()) {
        return fail_terminal("idle terminal request: " + requested.to_string());
    }
    bool terminal_ready = false;
    const auto terminal_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!terminal_ready && std::chrono::steady_clock::now() < terminal_deadline) {
        chast::TerminalResult result;
        while (client->take_terminal_result(result)) {
            if (result.terminal_id != terminal_id) continue;
            if (result.code != chast::TerminalCode::Ok) {
                return fail_terminal("idle terminal refused: " + result.reason);
            }
            terminal_ready = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!terminal_ready) return fail_terminal("idle terminal did not open");
    if (const chast::Error opened = client->open_terminal_input(terminal_id); !opened.ok()) {
        return fail_terminal("idle terminal input: " + opened.to_string());
    }
    auto type_terminal = [&](const std::string& command) {
        return client->send_terminal_input(
            terminal_id, reinterpret_cast<const uint8_t*>(command.data()), command.size(),
            std::chrono::seconds(1));
    };
    auto drain_terminal = [&]() {
        size_t bytes = 0;
        std::vector<uint8_t> data;
        bool ended = false;
        while (client->take_terminal_output(terminal_id, data, ended)) {
            bytes += data.size();
        }
        return bytes;
    };
    for (int step = 0; step < 8; ++step) {
        const chast::Error sent = type_terminal("echo CHAST_IDLE_INPUT\r");
        if (!sent.ok()) {
            return fail_terminal("the host closed an active terminal: " + sent.to_string());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        drain_terminal();
    }
    if (host->status().state != chast::HostState::Streaming) {
        return fail_terminal("terminal typing did not keep the session active");
    }
    // A child producing output without viewer input must NOT keep the host
    // alive. Ping only loopback; session teardown closes the pseudo console.
    if (const chast::Error sent = type_terminal("ping -t 127.0.0.1\r"); !sent.ok()) {
        return fail_terminal("idle output command: " + sent.to_string());
    }
    const auto quiet_started = std::chrono::steady_clock::now();
    bool background_output = false;
    // Quiet again: one more timeout window must end the session by itself,
    // even while the terminal is still producing output.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline &&
           host->status().state == chast::HostState::Streaming) {
        const size_t bytes = drain_terminal();
        if (bytes != 0 && std::chrono::steady_clock::now() - quiet_started >
                              std::chrono::milliseconds(750)) {
            background_output = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const bool stopped = host->status().state != chast::HostState::Streaming;
    // A multi-viewer host copies a worker's stats to the listener while it
    // reaps the worker, so the counter can trail the state by a poll tick.
    uint64_t idle_closes = 0;
    const auto stats_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < stats_deadline) {
        idle_closes = host->status().stats.idle_disconnects;
        if (idle_closes != 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    client.reset();
    host->stop();
    if (!background_output) {
        *detail = "the terminal did not produce background output during idle detection";
        return false;
    }
    if (!stopped) {
        *detail = "the host kept an idle session open past the timeout";
        return false;
    }
    if (idle_closes != 1) {
        *detail = "the host counted " + std::to_string(idle_closes) +
                  " idle close(s) for one idle session";
        return false;
    }

    // Timeout off: the same quiet session must stay open.
    const uint16_t off_port = static_cast<uint16_t>(port + 1);
    std::string off_error;
    std::unique_ptr<chast::HostServer> off_host = start_probe_host(
        off_port, [](chast::HostSettings&) {}, &off_error);
    if (!off_host) {
        *detail = "timeout-off host: " + off_error;
        return false;
    }
    chast::QuicClientConfig off_config;
    off_config.host = "127.0.0.1";
    off_config.port = off_port;
    off_config.idle_timeout_ms = 5000;
    off_config.pinned_fingerprint = off_host->status().fingerprint;
    off_config.password = "open-sesame";
    std::unique_ptr<chast::QuicSession> off_client =
        chast::QuicSession::create_client(off_config, &off_error);
    if (!off_client) {
        *detail = "timeout-off client: " + off_error;
        off_host->stop();
        return false;
    }
    chast::ServerInfo off_info;
    chast::Error off_connected = off_client->connect(std::chrono::seconds(10));
    chast::Error off_handshaken =
        off_connected.ok() ? off_client->handshake(off_info, std::chrono::seconds(10),
                                                   chast::kDisplayAuto)
                           : off_connected;
    if (!off_handshaken.ok()) {
        *detail = "the timeout-off viewer did not connect: " + off_handshaken.to_string();
        off_client.reset();
        off_host->stop();
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(kIdleMs + 500));
    const bool still_open = off_host->status().state == chast::HostState::Streaming;
    const uint64_t off_closes = off_host->status().stats.idle_disconnects;
    off_client.reset();
    off_host->stop();
    if (!still_open) {
        *detail = "a host without a timeout closed a quiet session";
        return false;
    }
    if (off_closes != 0) {
        *detail = "a host without a timeout counted an idle close";
        return false;
    }
    return true;
}

// The HostServer wiring, not just the transport callbacks: a service with no
// permanent password refuses every viewer and names the reason, the
// interactive host exposes a rotatable temporary password, and a wrong
// permanent password is refused through the settings -> policy path.
bool host_security_wiring_works(uint16_t port, std::string* detail) {
    {
        chast::HostServerConfig config;
        config.settings.bind_address = "127.0.0.1";
        config.settings.port = port;
        config.service_mode = true;
        config.serve_once = true;
        std::string error;
        std::unique_ptr<chast::HostServer> server =
            chast::HostServer::create(std::move(config), &error);
        if (!server) {
            *detail = "service server: " + error;
            return false;
        }
        server->start();
        const std::string pin = server->status().fingerprint;
        const ProbePasswordHandshake refused =
            probe_password(port, pin, "", std::chrono::seconds(5));
        server->stop();
        if (refused.status != chast::Status::PermissionDenied ||
            refused.denial != chast::AccessDenial::PasswordRequired ||
            refused.error.find("permanent password") == std::string::npos) {
            *detail = "the service without a password did not refuse by name: " +
                      refused.error + (refused.denial
                                           ? " (code " +
                                                 std::to_string(static_cast<int>(*refused.denial)) +
                                                 ")"
                                           : " (no denial code)");
            return false;
        }
    }

    {
        chast::HostServerConfig config;
        config.settings.bind_address = "127.0.0.1";
        config.settings.port = static_cast<uint16_t>(port + 1);
        config.settings.auth_mode = chast::HostAuthMode::Both;
        std::string error;
        std::unique_ptr<chast::HostServer> server =
            chast::HostServer::create(std::move(config), &error);
        if (!server) {
            *detail = "interactive server: " + error;
            return false;
        }
        const chast::HostStatus first = server->status();
        if (first.temporary_password.size() != 6 ||
            first.temporary_password.find_first_not_of("0123456789") != std::string::npos) {
            *detail = "the interactive host did not publish a six-digit temporary password";
            server->stop();
            return false;
        }
        const std::string refreshed = server->refresh_temporary_password();
        if (refreshed.size() != 6 || refreshed == first.temporary_password ||
            server->status().temporary_password != refreshed) {
            *detail = "refreshing the temporary password did not publish a new one";
            server->stop();
            return false;
        }
        server->stop();
    }

    {
        const uint16_t password_port = static_cast<uint16_t>(port + 2);
        chast::HostServerConfig config;
        config.settings.bind_address = "127.0.0.1";
        config.settings.port = password_port;
        config.settings.auth_mode = chast::HostAuthMode::Password;
        config.settings.password_hash = chast::hash_password("open-sesame");
        config.serve_once = true;
        std::string error;
        std::unique_ptr<chast::HostServer> server =
            chast::HostServer::create(std::move(config), &error);
        if (!server) {
            *detail = "password server: " + error;
            return false;
        }
        server->start();
        const std::string pin = server->status().fingerprint;
        const ProbePasswordHandshake refused =
            probe_password(password_port, pin, "wrong", std::chrono::seconds(5));
        server->stop();
        if (refused.status != chast::Status::PermissionDenied ||
            refused.denial != chast::AccessDenial::WrongPassword) {
            *detail = "the wrong permanent password was not named: " + refused.error;
            return false;
        }
    }
    return true;
}

int run_verify(const Options& options) {
    Options local = options;
    if (local.seconds <= 0.0) {
        local.seconds = 5.0;
    }
    // A fingerprint the caller passed by hand is the one to check against; the
    // normal loopback run pins whatever identity the local server presents.
    local.insecure = false;
    // The loopback always covers the token path. A caller-supplied token is
    // reused so a manual `serve --token`/`connect --token` pair matches.
    if (local.token.empty()) {
        local.token = generate_token();
    }
    local.token_reuse = false;
    // The loopback check always covers the input channel: the server injects
    // in dry-run mode, so the events travel the whole path without touching
    // the real pointer.
    local.input = true;
    // Clipboard text is covered both ways too. The server gets an in-memory
    // backend, so the real clipboard is never read or written.
    local.clipboard = true;
    local.fake_clipboard = std::make_shared<FakeClipboard>();
    // Chat is covered both ways too: the host greets the viewer at the stream
    // announcement, the viewer replies once live, and both sides record what
    // they received for the exact-match checks below. The viewer also sends
    // one composed text block (protocol v36) that the host injects as Unicode.
    local.chat_probe = std::make_shared<ChatProbe>();
    // Audio is covered with a generated tone and the real AAC codec, so the
    // check runs the same path without touching the machine's sound devices.
    local.audio = true;
    local.synthetic_audio = true;
    if (local.microphone) {
        // The host plays the uplink into an in-memory recorder, and the viewer
        // needs about two seconds between opening and closing CMIC.
        local.microphone_recorder = std::make_shared<MicrophoneRecorder>();
        if (local.seconds < 5.0) {
            local.seconds = 5.0;
        }
    }
    if (local.privacy) {
        // The overlay is held for about a second and a half so frames keep
        // arriving while it is up, then released; the session must outlive
        // both answers.
        if (local.seconds < 6.0) {
            local.seconds = 6.0;
        }
    }
    if (local.sas) {
        // The request goes out 1.2 s in; keep the session open long enough for
        // the answer and the frames that follow it.
        if (local.seconds < 4.0) {
            local.seconds = 4.0;
        }
    }
    if (local.stream_options) {
        // Start at the explicit Best preset; Balanced must lower its ratio.
        local.quality = 1.5f;
        // Four serialized requests wait for their answers and the StreamInfo
        // that follows each applied change; a codec switch also waits out the
        // host's one-second rebuild cooldown before it is restored.
        if (local.seconds < 10.0) {
            local.seconds = 10.0;
        }
    }
    // Cover the mid-session description path: the sender re-announces the
    // current stream two seconds in.
    local.reannounce = true;
    // Cover the live resize path too: the host scales the published picture to
    // 75% once, 2.5 s in. An explicit --resolution overrides the percentage.
    if (local.resolution == 0) {
        local.resolution = 75;
    }
    if (local.seconds < 3.0) {
        local.seconds = 3.0;
    }
    // The display-mode probe walks four serialized requests, each spaced past
    // the host's one-second rate limit, and every real change waits for
    // capture to come back at the new size. Hold the session open long enough
    // for the whole walk even when --seconds is small.
    if (local.display_mode && local.seconds < 20.0) {
        local.seconds = 20.0;
    }
    if (local.file_upload) {
        // Twelve serialized offers include streamed files, metadata-only
        // folders and two planned refusals. Keep the loopback observation long
        // enough to complete every stage on a slow debugger host.
        if (local.seconds < 10.0) {
            local.seconds = 10.0;
        }
        // Keep the probe out of the operator's Downloads folder: the host gets
        // a fresh temporary directory it can write into without prompting.
        std::error_code ec;
        const std::filesystem::path dir =
            std::filesystem::temp_directory_path(ec) / "chast-quic-upload";
        if (!ec) {
            std::filesystem::remove_all(dir, ec);
        }
        if (!ec) {
            std::filesystem::create_directories(dir, ec);
        }
        if (ec) {
            std::fprintf(stderr, "could not prepare the upload directory: %s\n",
                         ec.message().c_str());
            return 1;
        }
        const std::u8string utf8 = dir.u8string();
        local.file_receive_dir.assign(utf8.begin(), utf8.end());
    }
    if (local.file_download) {
        // The host hashes the file before it offers it; the transfer itself
        // needs a few frame-loop passes.
        if (local.seconds < 6.0) {
            local.seconds = 6.0;
        }
        std::error_code ec;
        const std::filesystem::path dir =
            std::filesystem::temp_directory_path(ec) / "chast-quic-download";
        // Rebuild the fixture: a hardened profile can deny writing into a
        // directory left over from an earlier run.
        if (!ec) {
            std::filesystem::remove_all(dir, ec);
        }
        if (!ec) {
            std::filesystem::create_directories(dir, ec);
        }
        const std::filesystem::path source =
            dir / (local.file_compression ? "chast-verify-compress.txt"
                                          : "chast-verify-download.bin");
        if (!ec) {
            const std::vector<uint8_t> payload =
                local.file_compression ? compression_probe_content(kFileCompressionProbeBytes)
                                       : file_probe_content(kFileProbeBytes);
            std::ofstream out(source, std::ios::binary | std::ios::trunc);
            if (!out) {
                ec = std::make_error_code(std::errc::io_error);
            } else {
                out.write(reinterpret_cast<const char*>(payload.data()),
                          static_cast<std::streamsize>(payload.size()));
                out.close();
                if (!out) {
                    ec = std::make_error_code(std::errc::io_error);
                }
            }
        }
        if (ec) {
            std::fprintf(stderr, "could not prepare the download source: %s\n",
                         ec.message().c_str());
            return 1;
        }
        const std::u8string utf8 = source.u8string();
        local.download_source.assign(utf8.begin(), utf8.end());
    }
    if (local.file_browse) {
        // The browse probe needs a deterministic tree below the host's
        // receive directory: one 300 KiB file and one hidden file at the
        // root, plus a subfolder with a small text file. It is rebuilt from
        // scratch every run.
        if (local.seconds < 6.0) {
            local.seconds = 6.0;
        }
        std::error_code ec;
        const std::filesystem::path dir =
            std::filesystem::temp_directory_path(ec) / "chast-quic-browse";
        if (!ec) {
            std::filesystem::remove_all(dir, ec);
        }
        if (!ec) {
            std::filesystem::create_directories(dir / "nested", ec);
        }
        if (!ec) {
            const std::vector<uint8_t> payload = file_probe_content(kFileProbeBytes);
            std::ofstream out(dir / "chast-verify-browse.bin",
                              std::ios::binary | std::ios::trunc);
            if (!out) {
                ec = std::make_error_code(std::errc::io_error);
            } else {
                out.write(reinterpret_cast<const char*>(payload.data()),
                          static_cast<std::streamsize>(payload.size()));
                out.close();
                if (!out) {
                    ec = std::make_error_code(std::errc::io_error);
                }
            }
        }
        if (!ec) {
            std::ofstream inner(dir / "nested" / "inner.txt",
                                std::ios::binary | std::ios::trunc);
            if (!inner) {
                ec = std::make_error_code(std::errc::io_error);
            } else {
                inner.write(kBrowseNestedText,
                            static_cast<std::streamsize>(sizeof(kBrowseNestedText) - 1));
                inner.close();
                if (!inner) {
                    ec = std::make_error_code(std::errc::io_error);
                }
            }
        }
        if (!ec) {
            std::ofstream hidden(dir / kBrowseHiddenName,
                                 std::ios::binary | std::ios::trunc);
            if (!hidden) {
                ec = std::make_error_code(std::errc::io_error);
            } else {
                hidden.write(kBrowseHiddenText,
                             static_cast<std::streamsize>(sizeof(kBrowseHiddenText) - 1));
                hidden.close();
                if (!hidden) {
                    ec = std::make_error_code(std::errc::io_error);
                }
            }
            if (!ec &&
                !SetFileAttributesW((dir / kBrowseHiddenName).c_str(),
                                    FILE_ATTRIBUTE_HIDDEN)) {
                ec = std::make_error_code(std::errc::io_error);
            }
        }
        if (ec) {
            std::fprintf(stderr, "could not prepare the browse directory: %s\n",
                         ec.message().c_str());
            return 1;
        }
        const std::u8string utf8 = dir.u8string();
        local.file_receive_dir.assign(utf8.begin(), utf8.end());
    }
    // The port-forward probe needs a real TCP endpoint: the host's relay dials
    // it and every byte travels viewer -> QUIC -> host -> TCP -> echo -> host
    // -> QUIC -> viewer. The endpoint stays up for the whole run.
    PortForwardEcho echo;
    if (local.port_forward || local.port_forward_local) {
        std::string echo_error;
        if (!echo.start(&echo_error)) {
            std::fprintf(stderr, "could not start the port-forward echo endpoint: %s\n",
                         echo_error.c_str());
            return 1;
        }
        local.forward_host = "127.0.0.1";
        local.forward_port = echo.port();
        local.allow_port_forward = true;
        if (local.seconds < 6.0) {
            local.seconds = 6.0;
        }
    }
    // The terminal probe opens a real shell on the in-process host; like the
    // port-forward relay it runs inside the session loop.
    if (local.terminal) {
        local.allow_terminal = true;
        if (local.seconds < 6.0) {
            local.seconds = 6.0;
        }
    }
    // The camera probe lists and opens a real device on the in-process host.
    // Media Foundation may take a moment to start the stream; the list round
    // trip alone (a host without a camera) finishes immediately.
    if (local.camera) {
        local.allow_camera = true;
        if (local.seconds < 10.0) {
            local.seconds = 10.0;
        }
    }
    const bool keep_file = !options.save.empty();
    // Concurrent verifies in one directory must not replay each other's
    // stream, so the scratch copy is unique per process and removed below.
    const std::string scratch =
        ".chast-quic-verify-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
        ".bin";
    const std::string path = keep_file ? options.save : scratch;
    // Remove the scratch stream on every return path, not only the normal end.
    struct ScratchRemover {
        const std::string* path;
        ~ScratchRemover() {
            if (path != nullptr) std::remove(path->c_str());
        }
    } scratch_remover{keep_file ? nullptr : &path};

    // Both ends must not open the same file: the sender's copy is the one the
    // offline replay checks.
    Options receiver_options = local;
    receiver_options.save.clear();
    // Exercise the wire request instead of leaving the choice to the server.
    if (receiver_options.merged) {
        receiver_options.display_set = true;
        receiver_options.display = chast::kDisplayAll;
    } else if (!receiver_options.display_set) {
        receiver_options.display_set = true;
        receiver_options.display = 0;
    }

    std::promise<ServerReady> listening;
    std::shared_future<ServerReady> server_ready = listening.get_future().share();
    ReceiverStats received;
    std::thread receiver([&] { received = run_receiver(receiver_options, server_ready); });
    SenderStats sent;
    std::thread sender([&] { sent = run_sender(local, path, &listening); });
    // Wait until the viewer's upload arrived, then let the host clipboard
    // change. That ordering is what proves the host's poll sends its own
    // change rather than echoing the upload.
    if (!local.fake_clipboard->wait_for_write(std::chrono::seconds(15))) {
        std::printf("     clipboard: the viewer's item never reached the host\n");
    }
    local.fake_clipboard->enable_update();
    sender.join();
    receiver.join();

    // The probe leaves the output in the other mode, so read the desktop only
    // after the host thread has ended and its guard has restored the original.
    bool session_end_mode_read = false;
    chast::DisplayModeInfo session_end_mode;
    if (local.display_mode) {
        std::string mode_error;
        const std::vector<chast::DisplayInfo> displays = chast::enumerate_displays();
        if (received.mode_display < displays.size()) {
            const std::vector<chast::DisplayMode> modes =
                chast::list_display_modes(displays[received.mode_display], &mode_error);
            for (const chast::DisplayMode& mode : modes) {
                if (mode.current) {
                    session_end_mode.width = mode.width;
                    session_end_mode.height = mode.height;
                    session_end_mode.refresh_hz = mode.refresh_hz;
                    session_end_mode_read = true;
                    break;
                }
            }
        }
        if (!session_end_mode_read) {
            std::printf("     the desktop mode after the session could not be read: %s\n",
                        mode_error.empty() ? "no current mode reported" : mode_error.c_str());
        }
    }

    // The host verifies the offer digest before renaming each file into place,
    // so comparing the stored bytes with the generated payload closes the
    // upload loop without trusting the viewer's own counters.
    bool fresh_file_on_disk_ok = false;
    bool resumed_file_on_disk_ok = false;
    bool nested_file_on_disk_ok = false;
    bool zero_file_on_disk_ok = false;
    bool empty_directories_on_disk_ok = false;
    bool conflict_file_preserved_ok = false;
    bool digest_file_absent = false;
    bool no_partial_left = false;
    std::string file_check_detail;
    if (local.file_upload) {
        const std::vector<uint8_t> expected = file_probe_content(kFileProbeBytes);
        auto read_all = [](const std::string& file_path, std::vector<uint8_t>& bytes) {
            std::ifstream stored_file(file_path, std::ios::binary);
            if (!stored_file) {
                return false;
            }
            bytes.assign(std::istreambuf_iterator<char>(stored_file),
                         std::istreambuf_iterator<char>());
            return true;
        };
        // C++20 builds the path from the UTF-8 bytes the options carry.
        auto from_utf8 = [](const std::string& text) {
            return std::filesystem::path(std::u8string(text.begin(), text.end()));
        };
        const std::filesystem::path directory = from_utf8(local.file_receive_dir);
        const std::filesystem::path nested_directory =
            directory / "chast-verify" / "nested";
        std::vector<uint8_t> stored;
        if (sent.received_file_paths.size() == kFileProbeStoredFiles) {
            fresh_file_on_disk_ok =
                read_all(sent.received_file_paths[0], stored) && stored == expected;
            stored.clear();
            resumed_file_on_disk_ok =
                read_all(sent.received_file_paths[1], stored) && stored == expected;
            stored.clear();
            const std::filesystem::path nested_path =
                from_utf8(sent.received_file_paths[2]);
            std::error_code nested_ec;
            nested_file_on_disk_ok =
                std::filesystem::equivalent(nested_path.parent_path(), nested_directory,
                                            nested_ec) &&
                !nested_ec && read_all(sent.received_file_paths[2], stored) &&
                stored == expected;
            stored.clear();
            const std::filesystem::path zero_path =
                from_utf8(sent.received_file_paths[3]);
            std::error_code zero_ec;
            zero_file_on_disk_ok =
                std::filesystem::equivalent(zero_path.parent_path(),
                                            directory / "chast-verify-mixed", zero_ec) &&
                !zero_ec && std::filesystem::is_regular_file(zero_path, zero_ec) &&
                !zero_ec && std::filesystem::file_size(zero_path, zero_ec) == 0 && !zero_ec;
        }
        auto plain_empty_directory = [](const std::filesystem::path& path) {
            std::error_code ec;
            return std::filesystem::is_directory(path, ec) && !ec &&
                   std::filesystem::is_empty(path, ec) && !ec;
        };
        empty_directories_on_disk_ok =
            plain_empty_directory(directory / "chast-verify-empty" / "parent" / "leaf") &&
            plain_empty_directory(directory / "chast-verify-mixed" / "tree" / "empty");
        const std::filesystem::path conflict_path =
            directory / "chast-verify" / "nested" / "chast-verify-nested.bin";
        std::error_code conflict_ec;
        conflict_file_preserved_ok =
            std::filesystem::is_regular_file(conflict_path, conflict_ec) && !conflict_ec &&
            read_all(conflict_path.string(), stored) && stored == expected;
        file_check_detail =
            "the host reported " + std::to_string(sent.received_file_paths.size()) +
            " stored file(s)";
        for (const std::string& stored_path : sent.received_file_paths) {
            file_check_detail += "\n       " + stored_path;
        }
        const std::filesystem::path digest_final = directory / "chast-verify-digest.bin";
        const std::filesystem::path digest_part = directory / "chast-verify-digest.bin.part";
        const std::filesystem::path digest_sidecar =
            directory / "chast-verify-digest.bin.part.chast";
        digest_file_absent = !std::filesystem::exists(digest_final) &&
                             !std::filesystem::exists(digest_part) &&
                             !std::filesystem::exists(digest_sidecar);
        no_partial_left = true;
        std::error_code ec;
        for (const std::filesystem::directory_entry& entry :
             std::filesystem::directory_iterator(directory, ec)) {
            const std::filesystem::path extension = entry.path().extension();
            if (extension == std::filesystem::path(L".part") ||
                extension == std::filesystem::path(L".chast")) {
                no_partial_left = false;
            }
        }
        if (ec) {
            no_partial_left = false;
        }
    }

    std::printf("---- loopback check ----\n");
    bool failed = false;
    auto check = [&](bool condition, const std::string& what) {
        std::printf("%s %s\n", condition ? "ok  " : "FAIL", what.c_str());
        if (!condition) {
            failed = true;
        }
    };

    check(sent.error.empty(), "sender completed");
    if (!sent.error.empty()) {
        std::printf("     sender: %s\n", sent.error.c_str());
    }
    check(received.error.empty(), "receiver completed");
    if (!received.error.empty()) {
        std::printf("     receiver: %s\n", received.error.c_str());
    }
    check(!sent.fingerprint.empty() && received.peer_fingerprint == sent.fingerprint,
          "the viewer connected to the pinned server identity");
    check(received.transport == local.transport,
          "the session moved over the requested transport");
    if (received.transport != local.transport) {
        std::printf("     transport: asked for %s, got %s\n", local.transport.c_str(),
                    received.transport.c_str());
    }
    check(!local.token.empty(), "the loopback ran with an access token");
    // The recording probe muxes the received access units into MP4 and reopens
    // the files, so the counts must line up with what the session carried.
    if (!options.record.empty()) {
        check(received.record_ok, "the viewer recorded parseable MP4 segments");
        if (!received.record_ok && !received.record_error.empty()) {
            std::printf("     recording: %s\n", received.record_error.c_str());
        }
        check(received.record_samples + received.record_skipped == received.received,
              "every received access unit was muxed or counted as pre-key-frame");
        check(received.record_keyframes == received.keyframes,
              "the recording kept every key frame the viewer saw");
        check(received.record_verified_samples == received.record_samples,
              "reopening the recordings read back every muxed sample");
        if (local.resolution < 100) {
            // The probe resized the stream once, so the recording must have
            // rolled over into a second segment rather than stop.
            check(received.record_files.size() == 2,
                  "the resolution change rolled the recording into a second segment");
        }
    }
    // Probes run on neighbouring ports so they cannot disturb the session
    // above.
    const uint16_t probe_base =
        options.port > 65530 ? static_cast<uint16_t>(options.port - 10) : options.port;
    {
        std::string detail;
        const bool rejected =
            pinned_client_rejects_other_identity(static_cast<uint16_t>(probe_base + 1), &detail);
        check(rejected, "a client pinned to another fingerprint rejects the server");
        if (!rejected) {
            std::printf("     mismatch probe: %s\n", detail.c_str());
        }
    }
    {
        std::string detail;
        const bool passed = access_control_works(static_cast<uint16_t>(probe_base + 2), &detail);
        check(passed, "wrong, spent and declined viewers are refused and told why");
        if (!passed) {
            std::printf("     access control probe: %s\n", detail.c_str());
        }
    }
    {
        std::string detail;
        const bool passed =
            pre_hello_timeout_works(static_cast<uint16_t>(probe_base + 7), &detail);
        check(passed, "a viewer that never sends Hello cannot keep the session slot");
        if (!passed) {
            std::printf("     pre-Hello timeout probe: %s\n", detail.c_str());
        }
    }
    {
        std::string detail;
        const bool passed =
            auth_and_permissions_work(static_cast<uint16_t>(probe_base + 4), &detail);
        check(passed, "password denial, approval mask and live permissions work");
        if (!passed) {
            std::printf("     auth/permission probe: %s\n", detail.c_str());
        }
    }
    {
        std::string detail;
        const bool passed =
            approval_liveness_works(static_cast<uint16_t>(probe_base + 9), &detail);
        check(passed, "a viewer that leaves during approval is not admitted");
        if (!passed) {
            std::printf("     approval liveness probe: %s\n", detail.c_str());
        }
    }
    {
        std::string detail;
        const bool passed = clipboard_gate_works(static_cast<uint16_t>(probe_base + 3), &detail);
        check(passed, "a clipboard-disabled server refuses to send and drops viewer updates");
        if (!passed) {
            std::printf("     clipboard gate probe: %s\n", detail.c_str());
        }
    }
    {
        std::string detail;
        const bool passed =
            annotation_roundtrip_works(static_cast<uint16_t>(probe_base + 24), &detail);
        check(passed, "annotation crosses QUIC in order without input permission");
        if (!passed) {
            std::printf("     annotation probe: %s\n", detail.c_str());
        }
    }
    if (local.annotation_overlay) {
        std::string detail;
        const bool passed =
            annotation_overlay_works(static_cast<uint16_t>(probe_base + 25), &detail);
        check(passed, "HostServer draws a visible click-through annotation overlay and tears it down");
        if (!passed) {
            std::printf("     annotation overlay probe: %s\n", detail.c_str());
        }
    }
    {
        std::string detail;
        const bool passed = audio_gate_works(static_cast<uint16_t>(probe_base + 5), &detail);
        check(passed, "an audio-disabled server announces it off and refuses to send");
        if (!passed) {
            std::printf("     audio gate probe: %s\n", detail.c_str());
        }
    }
    if (local.microphone) {
        std::string detail;
        const bool passed =
            microphone_gate_works(static_cast<uint16_t>(probe_base + 18), &detail);
        check(passed, "a microphone-disabled host refuses CMIC and keeps streaming video");
        if (!passed) {
            std::printf("     microphone gate probe: %s\n", detail.c_str());
        }
    }
    if (local.privacy) {
        std::string detail;
        const bool passed =
            privacy_gate_works(static_cast<uint16_t>(probe_base + 19), &detail);
        check(passed, "a privacy-disabled host refuses the request and keeps streaming video");
        if (!passed) {
            std::printf("     privacy gate probe: %s\n", detail.c_str());
        }
    }
    if (local.sas) {
        check(received.sas_updates >= 1, "the host answered the Ctrl+Alt+Del request");
        check(received.sas_ok_seen, "the host reported the SAS as sent");
        check(sent.sas_requests == 1, "the host counted one SAS request");
        check(sent.sas_failures == 0, "the host recorded no SAS failure");
        if (!received.sas_ok_seen) {
            std::printf("     SAS answer: code %u%s%s\n",
                        static_cast<unsigned>(received.sas_last_code),
                        received.sas_last_reason.empty() ? "" : ": ",
                        received.sas_last_reason.c_str());
        }
        std::string detail;
        const bool passed =
            sas_unsupported_works(static_cast<uint16_t>(probe_base + 20), &detail);
        check(passed, "a host without the secure-desktop path reports SAS unsupported");
        if (!passed) {
            std::printf("     SAS gate probe: %s\n", detail.c_str());
        }
    }
    if (local.idle_disconnect) {
        std::string detail;
        const bool passed =
            idle_disconnect_works(static_cast<uint16_t>(probe_base + 22), &detail);
        check(passed, "an idle session closes itself and an active one stays open");
        if (!passed) {
            std::printf("     idle disconnect probe: %s\n", detail.c_str());
        }
    }
    {
        std::string detail;
        const bool passed =
            host_security_wiring_works(static_cast<uint16_t>(probe_base + 6), &detail);
        check(passed, "service mode demands a password and the temporary password rotates");
        if (!passed) {
            std::printf("     host security probe: %s\n", detail.c_str());
        }
    }
    {
        std::string detail;
        const bool passed =
            secure_auth_wiring_works(static_cast<uint16_t>(probe_base + 12), &detail);
        check(passed, "two-factor, trusted devices, lockout and the allow-list work");
        if (!passed) {
            std::printf("     secure auth probe: %s\n", detail.c_str());
        }
    }
    check(sent.encoded > 0, "the sender produced frames");
    check(sent.encoded == received.received, "every sent access unit was received");
    check(received.decoded == received.received,
          "every received access unit decoded to exactly one picture");
    check(received.keyframes > 0 && sent.keyframes == received.keyframes,
          "key-frame counts agree");
    if (options.keyframe_request_ms > 0) {
        check(sent.keyframes >= 2, "a key-frame request produced another IDR");
    }
    check(received.crc_errors == 0, "no payload CRC errors");
    check(received.decode_errors == 0, "no decode errors");
    check(received.gaps == 0, "no sequence gaps");
    check(received.protocol_errors == 0, "no protocol violations");
    check(received.latency.valid && received.latency.replies > 0,
          "the client received a latency reply");
    check(received.latency.valid && received.latency.rtt_us > 0 &&
              received.latency.rtt_us < 1000000,
          "the measured round trip is plausible");
    check(received.frames_without_capture == 0,
          "every received frame carried its capture timestamp");
    // A software encoder shares the CPU with the receiver, so a 1080p30
    // composited stream can trail capture by about a second on a machine with
    // no hardware encoder (Auto falls back to software VP9). The hardware
    // paths keep the one-second bound, so a real stall there fails.
    const auto software_encoder = [](const std::string& name) {
        return name.find("libvpx") != std::string::npos ||
               name.find("libx264") != std::string::npos ||
               name.find("libaom") != std::string::npos;
    };
    const double frame_age_limit_ms = software_encoder(sent.encoder) ? 3000.0 : 1000.0;
    check(received.last_frame_age_ms >= -100.0 &&
              received.last_frame_age_ms <= frame_age_limit_ms,
          "the measured frame age is plausible (" +
              std::to_string(static_cast<long long>(received.last_frame_age_ms)) +
              " ms via " + sent.encoder + ")");
    check(received.desktop_states > 0 && received.desktop_kind == chast::DesktopKind::Default,
          "the host reported the Default desktop to the viewer");
    if (local.privacy) {
        check(received.privacy_updates >= 2, "the host answered both privacy requests");
        check(received.privacy_on_seen, "the host reported the overlay as active");
        check(received.privacy_off_seen && !received.privacy_last_enabled,
              "the host reported the overlay as off again");
        check(sent.privacy_mode_changes == 2,
              "the host applied the on and off requests");
        check(!sent.privacy_mode_active, "the overlay was gone when the session ended");
        check(received.privacy_frames > 0,
              "capture kept running while the overlay was up");
        const bool shown_desktop = received.privacy_luma_before < 0.0
                                       ? received.privacy_luma_last > 5.0
                                       : std::fabs(received.privacy_luma_last -
                                                   received.privacy_luma_before) <= 30.0;
        check(shown_desktop, "the captured picture was not the black overlay");
        check(received.privacy_frames_after_off > 0,
              "video continued after privacy mode ended");
        if (!shown_desktop) {
            std::printf("     privacy frames: %llu under the overlay, luma %.1f before %.1f\n",
                        static_cast<unsigned long long>(received.privacy_frames),
                        received.privacy_luma_last, received.privacy_luma_before);
        }
    }
    if (local.stream_options) {
        const uint16_t host_fps =
            static_cast<uint16_t>(options.framerate == 0 ? 30 : options.framerate);
        const uint16_t capped_fps = (std::min)(host_fps, static_cast<uint16_t>(15));
        check(received.stream_option_results >= 4,
              "the host answered every stream preference request");
        check(received.stream_option_change_update_seen &&
                  received.stream_option_change_fps == capped_fps &&
                  received.stream_option_change_quality == chast::StreamQuality::Balanced,
              "a Balanced request with a 15 fps ceiling was applied and announced");
        check(received.stream_option_restore_update_seen &&
                  received.stream_option_restore_update_fps == host_fps,
              "the restored quality and frame rate were announced");
        check(received.stream_option_rate_update_seen,
              "a quality-only change was applied and announced");
        if (received.stream_option_rate_encoder.find("libvpx") != std::string::npos) {
            // libvpx applies a new rate through the encoder config without a
            // restart, so a bitrate-only change must not cost a key frame.
            check(received.stream_option_rate_keyframes == 0,
                  "a VP9 bitrate-only change kept the coded sequence (no IDR)");
            if (received.stream_option_rate_keyframes != 0) {
                std::printf("     VP9 rate update: %llu keyframe(s)\n",
                            static_cast<unsigned long long>(
                                received.stream_option_rate_keyframes));
            }
        } else if (received.stream_option_base_codec == chast::VideoCodec::H264) {
            // libavcodec's QSV encoder flushes and resets the MFX session for
            // a rate change, so the host must force the one IDR the encoder
            // reported as required. oneVPL's H.264 tiers reset continuously
            // and NVENC/AMF update in place, so neither may cost a key frame.
            const bool resets =
                received.stream_option_rate_encoder.find("qsv") != std::string::npos;
            const uint64_t expected = resets ? 1u : 0u;
            check(received.stream_option_rate_keyframes == expected,
                  resets ? "a bitrate-only change cost the QSV session reset (one IDR)"
                         : "a bitrate-only change kept the coded sequence (no IDR)");
            if (received.stream_option_rate_keyframes != expected) {
                std::printf("     rate-only change: %llu keyframe(s) via %s\n",
                            static_cast<unsigned long long>(
                                received.stream_option_rate_keyframes),
                            received.stream_option_rate_encoder.c_str());
            }
        } else {
            // mfx-gen's HEVC encoder cannot reset its session, so the host
            // reopens it and pays the IDR. Other drivers may continue instead.
            std::printf("     rate-only change: %llu keyframe(s) on %s\n",
                        static_cast<unsigned long long>(received.stream_option_rate_keyframes),
                        chast_tools::codec_name(received.stream_option_base_codec));
        }
        check(received.stream_option_alt_seen, "the host answered the other encoder family");
        if (received.stream_option_alt_ok) {
            check(received.stream_option_codec_restored,
                  "the host produced the other encoder family and switched back");
        } else {
            check(received.stream_option_alt_unsupported,
                  "the host retained an unusable vote and reported the working codec");
            if (received.stream_option_alt_unsupported) {
                const chast::VideoCodec alt_codec =
                    received.stream_option_base_codec == chast::VideoCodec::Hevc
                        ? chast::VideoCodec::H264
                        : chast::VideoCodec::Hevc;
                std::printf("     encoder probe: %s is unavailable: %s\n",
                            chast_tools::codec_name(alt_codec),
                            received.stream_option_alt_reason.c_str());
            }
        }
        const uint64_t expected_requests = received.stream_option_alt_ok ? 7u : 6u;
        const uint64_t expected_changes = received.stream_option_alt_ok ? 6u : 4u;
        const uint64_t expected_failures = 0;
        check(sent.stream_option_requests == expected_requests,
              "the host counted every stream preference request");
        check(sent.stream_option_changes == expected_changes,
              "the host applied exactly the requests that changed the stream");
        check(sent.stream_option_failures == expected_failures,
              "unusable preferences do not count as failed requests");
        if (sent.stream_option_requests != expected_requests ||
            sent.stream_option_changes != expected_changes ||
            sent.stream_option_failures != expected_failures) {
            std::printf("     stream options: %llu request(s), %llu change(s), "
                        "%llu failure(s)\n",
                        static_cast<unsigned long long>(sent.stream_option_requests),
                        static_cast<unsigned long long>(sent.stream_option_changes),
                        static_cast<unsigned long long>(sent.stream_option_failures));
        }
    }
    check(received.target_bitrate > 0, "the viewer saw the server's target bitrate");
    check(sent.target_bitrate > 0, "the server exposed adaptive-bitrate telemetry");
    check(sent.rtt_ms > 0.0, "the host sampled transport RTT");
    check(sent.abr_changes == 0, "the clean loopback stayed at the configured bitrate");
    if (local.display_mode) {
        // The probe ends in the other mode, so the first announcement is
        // compared with the mode the session started from.
        check(received.hello_width == received.mode_original_width &&
                  received.hello_height == received.mode_original_height,
              "the first HelloAck published the original mode's source size");
    } else {
        check(received.hello_width == received.source_width &&
                  received.hello_height == received.source_height,
              "the first HelloAck published the source size at full resolution");
    }
    const bool resize_expected = local.resolution < 100;
    if (resize_expected) {
        check(sent.resolution_percent == local.resolution,
              "the probe scaled the published picture");
        check(sent.resolution_changes == 1, "the published resolution changed once");
        check(sent.width < sent.source_width && sent.height < sent.source_height,
              "the announced picture is smaller than the captured source");
    } else {
        check(sent.resolution_changes == 0, "no resolution change was requested");
        check(sent.width == sent.source_width && sent.height == sent.source_height,
              "the picture kept the captured source size");
    }
    check(sent.framerate > 0 && received.framerate == sent.framerate,
          "the viewer saw the frame rate the host captured at");
    check(sent.framerate == options.framerate,
          "a clean path keeps the configured frame rate");
    check(sent.stats_received, "the client's closing statistics reached the server");
    if (sent.stats_received) {
        check(sent.peer.received == received.received, "server-side receive count agrees");
        check(sent.peer.decoded == received.decoded, "server-side decode count agrees");
        check(sent.peer.digest == received.digest, "server-side content digest agrees");
    }
    check(received.width == sent.width && received.height == sent.height,
          "decoded picture size matches the encoded size");
    const uint64_t expected_updates =
        (resize_expected ? 2 : 1) + (local.display_mode ? 3 : 0) +
        (local.stream_options ? (received.stream_option_alt_ok ? 6u : 4u) : 0u);
    check(sent.stream_updates_sent == expected_updates,
          "the server re-announced the stream mid-session");
    check(received.stream_updates == sent.stream_updates_sent,
          "the viewer received every stream update");
    check(received.source_width == sent.source_width &&
              received.source_height == sent.source_height,
          "the announced source size stayed the captured desktop size");
    if (received.stream_updates > 0) {
        const chast::ServerInfo& update = received.last_update;
        check(update.codec == sent.codec && update.width == sent.width &&
                  update.height == sent.height && update.source_width == sent.source_width &&
                  update.source_height == sent.source_height &&
                  update.origin_x == sent.origin_x && update.origin_y == sent.origin_y &&
                  update.displays.size() == sent.displays.size() &&
                  update.audio.enabled == sent.audio_info.enabled &&
                  update.audio.sample_rate == sent.audio_info.sample_rate &&
                  update.audio.channels == sent.audio_info.channels,
              "the stream update described the running stream");
    }

    if (local.merged) {
        check(sent.display_merged, "the host streamed the merged layout");
        check(received.hello_merged, "HelloAck marked the stream as a merged layout");
        check(sent.requested_display == chast::kDisplayAll,
              "the server saw the viewer's merged-layout request");
        check(!received.displays.empty(), "the merged layout listed its member displays");
        bool union_matches = !received.displays.empty();
        int32_t left = 0;
        int32_t top = 0;
        int32_t right = 0;
        int32_t bottom = 0;
        if (union_matches) {
            left = received.displays.front().left;
            top = received.displays.front().top;
            right = received.displays.front().right;
            bottom = received.displays.front().bottom;
            for (const chast::DisplayDescription& display : received.displays) {
                left = (std::min)(left, display.left);
                top = (std::min)(top, display.top);
                right = (std::max)(right, display.right);
                bottom = (std::max)(bottom, display.bottom);
            }
            union_matches =
                left == received.origin_x && top == received.origin_y &&
                static_cast<uint32_t>(right - left) == received.source_width &&
                static_cast<uint32_t>(bottom - top) == received.source_height;
        }
        check(union_matches, "the merged canvas is the union of its member displays");
        bool inside_canvas = union_matches;
        for (const chast::DisplayDescription& display : received.displays) {
            inside_canvas = inside_canvas && display.left >= left && display.top >= top &&
                            display.right <= right && display.bottom <= bottom;
        }
        check(inside_canvas, "every member display lies inside the merged canvas");
        check(received.display_switch_results == 2 && received.display_switch_ok == 1,
              "the host accepted the merge request while the merged stream ran");
        check(received.display_switch_refused == 1 &&
                  received.last_switch_code == chast::DisplaySwitchCode::NotFound,
              "a switch past the merged member list was refused as not found");
        check(sent.display_switches == 1 && sent.display_switch_failures == 1,
              "the host counted the merged no-op and the refusal");
    }

    if (local.input) {
        check(sent.input_enabled, "the server announced input as enabled");
        check(received.input_enabled, "the client saw input enabled in HelloAck");
        check(received.origin_x == sent.origin_x && received.origin_y == sent.origin_y,
              "the viewer saw the captured output's virtual-desktop origin");
        bool displays_same =
            !sent.displays.empty() && sent.displays.size() == received.displays.size();
        for (size_t i = 0; displays_same && i < sent.displays.size(); ++i) {
            displays_same = same_display(sent.displays[i], received.displays[i]);
        }
        check(displays_same, "the display list arrived intact and in order");
        size_t primary_count = 0;
        bool captured_listed = false;
        for (const chast::DisplayDescription& display : received.displays) {
            if (display.primary) {
                ++primary_count;
            }
            if (display.left == sent.origin_x && display.top == sent.origin_y &&
                static_cast<uint32_t>(display.right - display.left) == sent.source_width &&
                static_cast<uint32_t>(display.bottom - display.top) == sent.source_height) {
                captured_listed = true;
            }
        }
        check(primary_count == 1, "exactly one display is marked primary");
        if (!local.merged) {
            check(captured_listed, "the captured output is listed among the displays");
        }
        check(sent.requested_display == static_cast<uint16_t>(receiver_options.display),
              "the server saw the viewer's display choice");
        if (!local.merged) {
            check(sent.display_index == receiver_options.display,
                  "the server captured the display the viewer asked for");
            bool requested_matches = receiver_options.display < received.displays.size();
            if (requested_matches) {
                const chast::DisplayDescription& chosen =
                    received.displays[receiver_options.display];
                requested_matches =
                    chosen.left == sent.origin_x && chosen.top == sent.origin_y &&
                    static_cast<uint32_t>(chosen.right - chosen.left) == sent.source_width &&
                    static_cast<uint32_t>(chosen.bottom - chosen.top) == sent.source_height;
            }
            check(requested_matches,
                  "the stream's origin and size are the requested display's rect");
        }
        check(sent.input_events.size() == received.input_sent.size(),
              "every input event reached the server");
        bool same = sent.input_events.size() == received.input_sent.size();
        for (size_t i = 0; same && i < received.input_sent.size(); ++i) {
            same = same_event(sent.input_events[i], received.input_sent[i]);
        }
        check(same, "input events arrived intact and in order");
        check(sent.input_stats.applied ==
                  injection_count(received.input_sent) +
                      (received.text_sent ? utf8_code_point_count(kViewerTextLine)
                                          : 0),
              "every input event was injected");
        check(sent.input_stats.rejected == 0 && sent.input_stats.failed == 0 &&
                  sent.input_stats.dropped == 0,
              "no input event was rejected, failed or dropped");
        check(sent.input_releases == 1, "the viewer's release request reached the server");
        if (!local.merged) {
            check(received.display_switch_results == 2,
                  "both mid-session switch requests were answered");
            check(received.display_switch_ok == 1,
                  "the host accepted a switch to the output already streaming");
            check(received.display_switch_refused == 1 &&
                      received.last_switch_code == chast::DisplaySwitchCode::NotFound,
                  "a switch past the announced list was refused as not found");
            check(received.switch_bad_index != chast::kDisplayAuto &&
                      received.last_switch_index == received.switch_bad_index,
                  "the refusal named the index the viewer asked for");
            check(!received.last_switch_reason.empty(),
                  "the refusal carried the host's reason");
            check(sent.display_switches == 1 && sent.display_switch_failures == 1,
                  "the host counted one accepted and one refused switch");
        }
    }

    if (local.display_mode) {
        check(received.mode_lists == 1, "the viewer read the streamed output's mode list");
        check(received.modes_code == chast::DisplayModeCode::Ok && received.modes.size() >= 2,
              "the host listed more than one mode for the output");
        size_t running_modes = 0;
        bool original_listed = false;
        for (const chast::DisplayModeInfo& mode : received.modes) {
            if (mode.current) {
                ++running_modes;
            }
            if (mode.current && mode.width == received.mode_original_width &&
                mode.height == received.mode_original_height &&
                mode.refresh_hz == received.mode_original_refresh) {
                original_listed = true;
            }
        }
        check(running_modes == 1 && original_listed,
              "the list marked exactly one running mode");
        const bool target_moves =
            received.mode_target_width != received.mode_original_width ||
            received.mode_target_height != received.mode_original_height;
        check(received.mode_plan_ready &&
                  (target_moves ||
                   received.mode_target_refresh != received.mode_original_refresh),
              "the probe picked another mode");
        check(received.mode_results == 5, "all five display mode requests were answered");
        check(received.mode_ok == 4 && received.mode_refused == 1,
              "the no-op, the change, the restore and the leave were accepted; the "
              "unsupported mode was refused");
        check(received.refused_mode_echoed &&
                  received.refused_mode_index == received.mode_display &&
                  received.refused_mode_width == received.mode_bad_width &&
                  received.refused_mode_height == received.mode_bad_height &&
                  received.refused_mode_refresh == received.mode_bad_refresh,
              "the refusal echoed the unsupported mode");
        check(!received.refused_mode_reason.empty(),
              "the refusal carried the host's reason");
        check(received.mode_change_update_seen &&
                  received.mode_change_source_width ==
                      (target_moves ? received.mode_target_width
                                    : received.mode_original_width) &&
                  received.mode_change_source_height ==
                      (target_moves ? received.mode_target_height
                                    : received.mode_original_height),
              "the change announced the new source size");
        check(received.mode_restore_update_seen &&
                  received.mode_restore_source_width == received.mode_original_width &&
                  received.mode_restore_source_height == received.mode_original_height,
              "the restore announced the original source size");
        check(received.mode_leave_update_seen &&
                  received.mode_leave_source_width ==
                      (target_moves ? received.mode_target_width
                                    : received.mode_original_width) &&
                  received.mode_leave_source_height ==
                      (target_moves ? received.mode_target_height
                                    : received.mode_original_height),
              "the session left the display in the new mode");
        check(received.source_width == received.mode_target_width &&
                  received.source_height == received.mode_target_height,
              "the last announcement described the mode the viewer left behind");
        check(session_end_mode_read &&
                  session_end_mode.width == received.mode_original_width &&
                  session_end_mode.height == received.mode_original_height &&
                  session_end_mode.refresh_hz == received.mode_original_refresh,
              "the host restored the desktop mode when the session ended");
        check(sent.display_mode_changes == 4 && sent.display_mode_failures == 1,
              "the host counted four accepted and one refused mode request");
    }

    if (local.clipboard) {
        check(sent.clipboard_enabled, "the server announced clipboard as enabled");        check(received.clipboard_enabled, "the client saw clipboard enabled in HelloAck");
        check(received.clipboard_over_limit_sent && received.clipboard_followup_sent,
              "the viewer injected an over-limit CCLB blob and a follow-up item");
        check(received.clipboard_sent == 2 && received.clipboard_errors == 0,
              "the viewer uploaded two valid rich clipboard items");
        check(sent.clipboard_received == 2,
              "the host accepted both valid items and dropped the over-limit blob (host received=" +
                  std::to_string(sent.clipboard_received) + ")");
        const chast::ClipboardContent upload =
            rich_clipboard_probe("chast clipboard: viewer upload \xE2\x9C\x93");
        const chast::ClipboardContent followup = rich_clipboard_probe(kClipboardAfterOverflow);
        check(local.fake_clipboard->writes == 2 &&
                  local.fake_clipboard->written.size() == 2 &&
                  same_clipboard_content(local.fake_clipboard->written[0], upload) &&
                  same_clipboard_content(local.fake_clipboard->written[1], followup),
              "the session survived the over-limit blob and the host wrote only the "
              "valid items (writes=" +
                  std::to_string(local.fake_clipboard->writes) + " recorded=" +
                  std::to_string(local.fake_clipboard->written.size()) + ")");
        check(sent.clipboard_sent == 1, "the host sent exactly one clipboard change");
        check(received.clipboard_received == 1,
              "the viewer received exactly one clipboard item");
        check(received.clipboard_contents.size() == 1 &&
                  same_clipboard_content(received.clipboard_contents.front(),
                                         local.fake_clipboard->updated),
              "the received item carried the host's text, HTML, RTF, DIB and PNG");
        check(!received.clipboard_contents.empty() &&
                  received.clipboard_contents.front().find(
                      chast::ClipboardFormat::Png) != nullptr,
              "the received clipboard item carried PNG image bytes");
        check(!received.clipboard_contents.empty() &&
                  received.clipboard_contents.front().text().size() >
                      chast::kMaxClipboardBytes,
              "the received text exceeded the legacy 256 KiB control limit");
    }

    if (local.chat_probe) {
        std::vector<std::string> host_lines;
        std::vector<std::string> host_texts;
        {
            std::lock_guard<std::mutex> lock(local.chat_probe->mutex);
            host_lines = local.chat_probe->host_received;
            host_texts = local.chat_probe->host_texts;
        }
        check(received.chat_probe, "the viewer ran the chat probe");
        check(received.chat_sent == 1 && received.chat_errors == 0,
              "the viewer sent exactly one chat line");
        check(received.chat_received == 1 && received.chat_texts.size() == 1 &&
                  received.chat_texts.front() == kHostChatLine,
              "the viewer received the host's chat line verbatim");
        check(host_lines.size() == 1 && host_lines.front() == kViewerChatLine,
              "the host received the viewer's chat line verbatim");
        check(sent.chat_sent == 1 && sent.chat_received == 1,
              "the host counted one chat line in each direction");
        check(received.text_sent == 1 && received.text_errors == 0,
              "the viewer sent exactly one composed text block");
        check(host_texts.size() == 1 && host_texts.front() == kViewerTextLine,
              "the host received the viewer's text block verbatim");
        check(sent.text_received == 1,
              "the host counted one composed text block for injection");
        if (received.chat_texts.size() != 1 || host_lines.size() != 1 ||
            host_texts.size() != 1) {
            std::printf("     chat: viewer received %zu, host received %zu, "
                        "host texts %zu, viewer errors %llu\n",
                        received.chat_texts.size(), host_lines.size(),
                        host_texts.size(),
                        static_cast<unsigned long long>(received.chat_errors));
        }
    }

    if (local.file_upload) {
        check(received.file_probe, "the viewer ran the file upload probe");
        check(received.file_offers_sent == kFileProbeOffers &&
                  received.file_answers == kFileProbeOffers,
              "the viewer made twelve file and folder offers and the host answered each");
        check(received.file_answer_codes.size() == kFileProbeOffers &&
                  std::all_of(received.file_answer_codes.begin(),
                              received.file_answer_codes.end() - 1,
                              [](chast::FileCode code) { return code == chast::FileCode::Ok; }) &&
                  received.file_answer_codes.back() == chast::FileCode::Refused,
              "the host accepted every valid offer and refused the file collision");
        check(received.file_answer_offsets.size() == kFileProbeOffers &&
                  received.file_answer_offsets[0] == 0 &&
                  received.file_answer_offsets[1] == 0 &&
                  received.file_answer_offsets[2] == kFileResumePrefix &&
                  std::all_of(received.file_answer_offsets.begin() + 3,
                              received.file_answer_offsets.end(),
                              [](uint64_t offset) { return offset == 0; }),
              "only the retry resumed at the prefix the truncated upload left");
        check(received.file_answer_reasons.size() == kFileProbeOffers &&
                  !received.file_answer_reasons.back().empty(),
              "the refused folder collision carried the host's reason");
        check(received.file_bytes_sent == 3 * kFileProbeBytes + kFileDigestBytes,
              "folders and the zero-byte file added no streamed bytes");
        check(received.file_results == kFileProbeResults &&
                  received.file_result_codes.size() == kFileProbeResults &&
                  received.file_result_codes[0] == chast::FileCode::Ok &&
                  received.file_result_codes[1] == chast::FileCode::IoError &&
                  received.file_result_codes[2] == chast::FileCode::Ok &&
                  received.file_result_codes[3] == chast::FileCode::Ok &&
                  received.file_result_codes[4] == chast::FileCode::IoError &&
                  std::all_of(received.file_result_codes.begin() + 5,
                              received.file_result_codes.end(),
                              [](chast::FileCode code) { return code == chast::FileCode::Ok; }),
              "the truncated and mis-hashed uploads were refused, the complete ones "
              "and folders completed");
        check(received.file_result_received.size() == kFileProbeResults &&
                  received.file_result_received[0] == kFileProbeBytes &&
                  received.file_result_received[1] == kFileResumePrefix &&
                  received.file_result_received[2] == kFileProbeBytes &&
                  received.file_result_received[3] == kFileProbeBytes &&
                  received.file_result_received[4] == kFileDigestBytes &&
                  std::all_of(received.file_result_received.begin() + 5,
                              received.file_result_received.end(),
                              [](uint64_t received) { return received == 0; }),
              "every result reported the bytes the host actually holds");
        check(received.file_result_reasons.size() == kFileProbeResults &&
                  !received.file_result_reasons[1].empty() &&
                  !received.file_result_reasons[4].empty(),
              "both refusals carried the host's reason");
        check(received.file_errors == 0, "the uploader saw no protocol errors");
        check(sent.files_received == kFileProbeStoredFiles &&
                  sent.file_bytes_received == 3 * kFileProbeBytes,
              "the host finalized four files while folders changed neither counter");
        check(fresh_file_on_disk_ok, "the fresh upload matches the offered payload");
        check(resumed_file_on_disk_ok, "the resumed upload matches the offered payload");
        check(nested_file_on_disk_ok,
              "the folder upload landed below its relative directory");
        check(zero_file_on_disk_ok, "the zero-byte file landed in the mixed folder");
        check(empty_directories_on_disk_ok,
              "the top-level and nested empty folders exist on disk");
        check(conflict_file_preserved_ok,
              "the refused folder collision left the regular file unchanged");
        check(digest_file_absent && no_partial_left,
              "the digest refusal left neither the file nor a partial behind");
        if (!fresh_file_on_disk_ok || !resumed_file_on_disk_ok ||
            !nested_file_on_disk_ok || !zero_file_on_disk_ok ||
            !empty_directories_on_disk_ok || !conflict_file_preserved_ok ||
            !digest_file_absent || !no_partial_left) {
            std::printf("     %s\n", file_check_detail.c_str());
        }
    }

    if (local.file_download) {
        const uint64_t expected_download =
            local.file_compression ? kFileCompressionProbeBytes : kFileProbeBytes;
        check(received.download_probe, "the viewer ran the file download probe");
        check(received.download_offers == 1, "the host offered exactly one download");
        check(received.download_bytes == expected_download,
              "the viewer received every offered byte");
        check(received.download_finished && received.download_ok,
              "the viewer accepted the host's file and its digest");
        check(sent.download_queued, "the host queued the download once the viewer attached");
        check(sent.files_sent == 1 && sent.file_bytes_sent == expected_download,
              "the host completed one download");
        check(sent.file_send_failures == 0, "the host's download path saw no failures");
        if (local.file_compression) {
            check(received.download_compressed,
                  "the compressible .txt arrived as a CFIL v2 block stream");
            check(received.download_wire_bytes < expected_download / 4,
                  "compression cut the CFIL body below a quarter of the file");
        } else {
            // The random .bin takes the v2 framing too, but every block falls
            // back to raw bytes, so the wire grows only by block headers.
            check(received.download_compressed &&
                      received.download_wire_bytes >= expected_download,
                  "incompressible blocks travel raw inside the v2 framing");
        }
        std::printf("     download wire: %llu bytes for %llu file bytes (v%d)\n",
                    static_cast<unsigned long long>(received.download_wire_bytes),
                    static_cast<unsigned long long>(expected_download),
                    received.download_compressed ? 2 : 1);
        if (!received.download_ok) {
            std::printf("     download: %s\n", received.download_error.c_str());
        }
    }

    if (local.file_browse) {
        check(received.browse_probe, "the viewer ran the shared-folder browse probe");
        check(received.browse_list_ok,
              "the viewer listed the shared folder and its subfolder");
        check(received.browse_hidden_ok,
              "the hidden file appeared only when the viewer asked for hidden entries");
        check(received.browse_root_entries == 2 && received.browse_nested_entries == 1,
              "both listings carried exactly the seeded entries");
        check(received.browse_negative_ok,
              "paths outside the shared folder were refused");
        check(received.browse_download_ok && received.browse_bytes == kFileProbeBytes,
              "the viewer downloaded the seeded file and its digest matched");
        check(sent.files_sent == 1 && sent.file_bytes_sent == kFileProbeBytes,
              "the host completed the viewer-requested 300 KiB download");
        check(received.browse_upload_ok,
              "the viewer uploaded a file into the browsed subfolder");
        check(sent.files_received == 1 &&
                  sent.file_bytes_received == sizeof(kBrowseUploadText) - 1,
              "the host stored the upload below that subfolder");
        check(received.browse_folder_ok,
              "the viewer created a folder below the browsed subfolder");
        check(received.browse_rename_ok,
              "the viewer renamed that folder and the listing followed");
        check(received.browse_remove_ok,
              "the viewer removed it and the listing followed");
        if (!received.browse_download_ok || !received.browse_upload_ok ||
            !received.browse_folder_ok || !received.browse_rename_ok ||
            !received.browse_remove_ok || !received.browse_error.empty()) {
            std::printf("     browse: %s\n",
                        received.browse_error.empty() ? "the probe did not finish"
                                                      : received.browse_error.c_str());
        }
    }

    if (local.port_forward_denied) {
        check(received.port_forward_probe,
              "the viewer ran the port-forward denial probe");
        check(received.forward_denied_ok,
              "the closed host gate refused the forward without hurting the session");
        if (!received.forward_error.empty()) {
            std::printf("     forward: %s\n", received.forward_error.c_str());
        }
    }

    if (local.port_forward_local) {
        check(received.port_forward_local_probe,
              "the viewer started its own port-forward listener");
        check(received.forward_local_ok &&
                  received.forward_local_bytes == kPortForwardProbeBytes,
              "a local TCP client got its payload back through the listener");
        if (!received.forward_local_error.empty()) {
            std::printf("     forward: %s\n", received.forward_local_error.c_str());
        }
    }

    if (local.terminal_denied) {
        check(received.terminal_probe, "the viewer ran the terminal denial probe");
        check(received.terminal_denied_ok,
              "the closed host gate refused the terminal without hurting the session");
        if (!received.terminal_error.empty()) {
            std::printf("     terminal: %s\n", received.terminal_error.c_str());
        }
    }

    if (local.terminal) {
        check(received.terminal_probe, "the viewer ran the terminal probe");
        check(received.terminal_code == chast::TerminalCode::Ok,
              "the host approved the terminal");
        check(received.terminal_marker_ok,
              "the console printed the command's own output before exiting");
        check(received.terminal_stop_code == chast::TerminalCode::Ok,
              "the console ended cleanly");
        if (!received.terminal_error.empty()) {
            std::printf("     terminal: %s\n", received.terminal_error.c_str());
        }
        if (!received.terminal_reason.empty()) {
            std::printf("     terminal reason: %s\n", received.terminal_reason.c_str());
        }
        if (!received.terminal_stop_reason.empty()) {
            std::printf("     terminal stop: %s\n", received.terminal_stop_reason.c_str());
        }
    }

    if (local.camera_denied) {
        check(received.camera_probe, "the viewer ran the camera denial probe");
        check(received.camera_denied_ok,
              "the closed host gate refused the camera list without hurting the session");
        if (!received.camera_error.empty()) {
            std::printf("     camera: %s\n", received.camera_error.c_str());
        }
    }

    if (local.camera) {
        check(received.camera_probe, "the viewer ran the camera probe");
        check(received.camera_list_ok, "the host answered the camera list");
        if (received.camera_count == 0) {
            // No webcam on this machine: the list round-trip is the whole
            // probe and the stream half is reported as skipped.
            std::printf("     camera: the host has no camera; stream checks skipped\n");
        } else {
            check(received.camera_frames > 0,
                  "the host opened the camera and sent encoded access units");
            check(received.camera_width > 0 && received.camera_height > 0,
                  "every camera frame named its size");
            check(received.camera_stop_ok,
                  "the host finished the camera stream after the stop request");
        }
        if (!received.camera_error.empty()) {
            std::printf("     camera: %s\n", received.camera_error.c_str());
        }
    }

    if (local.port_forward) {
        check(received.port_forward_probe, "the viewer ran the port-forward probe");
        check(received.forward_code == chast::PortForwardCode::Ok,
              "the host approved the forward target");
        check(received.forward_bytes_sent == kPortForwardProbeBytes,
              "the viewer pushed the whole payload through the forward");
        check(received.forward_echo_ok &&
                  received.forward_bytes_received == kPortForwardProbeBytes,
              "the relay echoed every byte back through real TCP");
        if (!received.forward_error.empty()) {
            std::printf("     forward: %s\n", received.forward_error.c_str());
        }
        if (!received.forward_reason.empty()) {
            std::printf("     forward reason: %s\n", received.forward_reason.c_str());
        }
    }

    if (local.audio) {
        check(sent.audio_announced, "the server announced the synthetic audio stream");
        check(received.audio_announced, "the client saw audio enabled in HelloAck");
        check(sent.audio_info.codec == chast::AudioCodec::Opus &&
                  sent.audio_info.sample_rate == 48000 && sent.audio_info.channels == 2 &&
                  sent.audio_info.frame_samples == chast::kOpusFrameSamples,
              "the announced audio format is Opus 48 kHz stereo, 960-sample frames");
        check(!sent.audio_info.extradata.empty(), "the server announced the Opus config");
        check(sent.audio_packets > 0 && sent.audio_bytes > 0, "the server sent audio packets");
        if (local.display_mode) {
            // Rebuilding capture and the encoder holds the host loop for a
            // moment; the capture queue is sized for a few hundred
            // milliseconds, so a short gap is expected. It must stay short and
            // must not turn into errors or losses on the wire.
            check(sent.audio_errors == 0 && sent.audio_dropped <= 8,
                  "the mode change cost at most a fraction of a second of audio");
        } else if (local.stream_options) {
            // Switching the encoder family rebuilds the encoder mid-session and
            // holds the host loop like a mode change. The full serial suite can
            // push the capture queue past its margin, so allow the same short
            // gap without permitting wire errors.
            check(sent.audio_errors == 0 && sent.audio_dropped <= 8,
                  "the encoder switch cost at most a fraction of a second of audio");
        } else {
            check(sent.audio_errors == 0 && sent.audio_dropped == 0,
                  "the host's audio path reported no errors or drops");
        }
        std::printf("     audio counters: queue drops %llu (capture %llu, send %llu), "
                    "stale drops %llu, errors %llu, max submit gap %llu ms, "
                    "max capture-to-submit age %llu ms\n",
                    static_cast<unsigned long long>(sent.audio_dropped),
                    static_cast<unsigned long long>(sent.audio_capture_dropped),
                    static_cast<unsigned long long>(sent.audio_send_dropped),
                    static_cast<unsigned long long>(sent.audio_stale_dropped),
                    static_cast<unsigned long long>(sent.audio_errors),
                    static_cast<unsigned long long>(sent.audio_max_submit_gap_ms),
                    static_cast<unsigned long long>(sent.audio_max_capture_age_ms));
        if (local.audio_stream) {
            check(!received.audio_datagram,
                  "the viewer's opt-out kept system audio on the reliable stream");
        } else {
            check(received.audio_datagram,
                  "the host chose the v35 QUIC DATAGRAM audio transport");
        }
        const uint64_t audio_lost =
            sent.audio_packets > received.audio_received
                ? sent.audio_packets - received.audio_received
                : 0;
        if (received.audio_datagram) {
            // Loss is the point of an unreliable transport; a clean loopback
            // must still come out nearly whole, which is what this bounds.
            check(received.audio_received > 0 && audio_lost * 50 <= sent.audio_packets,
                  "the datagram transport delivered at least 98% of sent audio packets");
        } else {
            check(received.audio_received == sent.audio_packets,
                  "every sent audio packet was received");
            check(received.audio_gaps == 0, "no audio sequence gaps");
        }
        check(received.audio_crc_errors == 0, "no audio payload CRC errors");
        check(received.audio_decode_errors == 0, "no audio decode errors");
        check(received.audio_protocol_errors == 0, "no audio protocol violations");
        check(received.audio_finished, "the audio stream ended with a FIN");
        check(received.audio_samples > 0 &&
                  std::fabs(received.audio_seconds - received.elapsed_seconds) < 1.0,
              "the decoded audio duration matches the session");
        check(received.audio_rms > 1000.0 && received.audio_rms < 15000.0,
              "the decoded tone carried the expected energy");
    }

    if (local.microphone) {
        check(sent.microphone_enabled, "the server announced the microphone as granted");
        check(received.microphone_announced,
              "the client saw the microphone grant in HelloAck");
        check(received.microphone_started && received.microphone_stopped,
              "the viewer opened and closed the CMIC stream");
        check(received.microphone_packets > 0 && received.microphone_send_errors == 0,
              "the viewer sent every microphone packet it captured");
        check(received.microphone_info.codec == chast::AudioCodec::Opus &&
                  received.microphone_info.sample_rate == 48000 &&
                  received.microphone_info.channels == 1 &&
                  received.microphone_info.frame_samples == chast::kOpusFrameSamples,
              "the CMIC stream carried 48 kHz mono Opus in 960-sample packets");
        check(sent.microphone_streams == 1, "the host accepted exactly one CMIC stream");
        check(sent.microphone_packets == received.microphone_packets,
              "every sent microphone packet reached the host");
        check(sent.microphone_bytes > 0 && sent.microphone_frames > 0,
              "the host decoded microphone frames");
        check(!sent.microphone_active, "closing CMIC ended the host's microphone stream");
        check(sent.microphone_errors == 0 && sent.microphone_underruns == 0,
              "the host's microphone path reported no errors or underruns");
        const MicrophoneRecorder::Result& recording = sent.microphone_recording;
        check(recording.packets > 0 && recording.samples > 0,
              "the injected host player received decoded microphone audio");
        check(recording.frequency_hz > 400.0 && recording.frequency_hz < 480.0,
              "the decoded microphone tone is 440 Hz");
        check(recording.rms > 1000.0 && recording.rms < 15000.0,
              "the decoded microphone tone carried the expected energy");
        if (!(recording.frequency_hz > 400.0 && recording.frequency_hz < 480.0) ||
            !(recording.rms > 1000.0 && recording.rms < 15000.0)) {
            std::printf("     microphone recording: %.0f Hz rms %.0f, %llu blocks, "
                        "%llu samples\n",
                        recording.frequency_hz, recording.rms,
                        static_cast<unsigned long long>(recording.packets),
                        static_cast<unsigned long long>(recording.samples));
        }
    }

    // A run that exercised the encoder preference switched codec families
    // mid-session, so the saved file holds two elementary streams back to back.
    // The single-codec replay below cannot read that by design; the plain
    // loopback (no --stream-options) keeps the check.
    if (!local.stream_options) {
        const StreamDigest replay =
            sent.codec == chast::VideoCodec::Vp9
                ? digest_unit_list(received.replay_units, sent.codec, sent.chroma)
                : digest_saved_stream(path, sent.codec);
        if (!replay.error.empty()) {
            std::printf("     replay: %s\n", replay.error.c_str());
        }
        check(replay.error.empty(), "the sent stream can be replayed offline");
        check(replay.units == sent.encoded,
              "offline replay covers the sent access units");
        check(replay.decoded == received.decoded,
              "offline decode produces the same frame count");
        check(replay.digest == received.digest,
              "offline decode produces the same content digest");
    } else {
        std::printf("     replay skipped: the preference probe mixed two codecs in one stream\n");
    }

    if (!keep_file) {
        std::remove(path.c_str());
        // verify records into scratch files; keep them only when --save asked
        // for this run's artifacts to be kept. A resolution change splits the
        // recording, so every segment is removed.
        for (const std::string& segment : received.record_files) {
            std::remove(segment.c_str());
        }
    } else {
        std::printf("saved the sent stream to %s\n", path.c_str());
        for (const std::string& segment : received.record_files) {
            std::printf("kept the recording at %s\n", segment.c_str());
        }
    }

    if (failed) {
        std::printf("QUIC loopback FAILED\n");
        return 1;
    }
    std::printf("QUIC loopback PASSED: %llu access units, %llu pictures, digest %016llX\n",
                static_cast<unsigned long long>(sent.encoded),
                static_cast<unsigned long long>(received.decoded),
                static_cast<unsigned long long>(received.digest));
    return 0;
}

// The manual weak-network acceptance in docs/weak-network-acceptance.md runs
// chast-netem as a separate process. This closes the same loop in one process:
// the relay listens on --port and forwards to the host on --port + 1, the path
// carries delay, jitter, loss and a bandwidth bottleneck for a window and is
// clean again afterwards, and the checks require the session to stay intact
// while the adaptive bitrate controller cuts and recovers.
int run_weak_network(const Options& options) {
    const int64_t probe_start_steady_us = steady_clock_us();
    // The documented profile: an 80 ms one-way path with 20 ms of jitter, 3%
    // loss and a 1 Mbps bottleneck, degraded for eight seconds and then clean.
    // A third of the 3 Mbps configured rate survives at the bottleneck, so the
    // controller must adjust bitrate and frame rate while retaining the
    // selected display geometry, as RustDesk's VideoQoS does. The
    // --netem-* options can replace individual values to isolate one impairment
    // (a loss-heavy, low-jitter probe for packet-level redundancy).
    constexpr double kDelayMs = 80.0;
    constexpr double kJitterMs = 20.0;
    constexpr double kLossPercent = 3.0;
    constexpr uint32_t kRateKbps = 1000;
    constexpr double kQueueMs = 500.0;
    constexpr double kDegradeAt = 4.0;
    constexpr double kRecoverAt = 12.0;
    constexpr double kMinimumSeconds = 25.0;
    constexpr uint32_t kDefaultBitrateKbps = 3000;

    // Overrides isolate one impairment at a time; only the documented profile
    // asserts ABR behavior, because a custom link may legitimately keep the
    // levers still.
    const double delay_ms =
        options.netem_delay_ms >= 0.0 ? options.netem_delay_ms : kDelayMs;
    const double jitter_ms =
        options.netem_jitter_ms >= 0.0 ? options.netem_jitter_ms : kJitterMs;
    const double loss_percent =
        options.netem_loss_percent >= 0.0 ? options.netem_loss_percent : kLossPercent;
    const uint32_t rate_kbps =
        options.netem_rate_kbps >= 0 ? static_cast<uint32_t>(options.netem_rate_kbps)
                                     : kRateKbps;
    const bool profile_overridden =
        options.netem_delay_ms >= 0.0 || options.netem_jitter_ms >= 0.0 ||
        options.netem_loss_percent >= 0.0 || options.netem_rate_kbps >= 0;

    Options local = options;
    local.insecure = false;
    if (local.token.empty()) {
        local.token = generate_token();
    }
    local.token_reuse = false;
    // The check is about the video path; drop every probe whose answer depends
    // on devices, input or files so a failure can only come from the link.
    local.input = false;
    local.input_real = false;
    local.input_dry_run = false;
    local.clipboard = false;
    local.send_clipboard.clear();
    local.fake_clipboard.reset();
    local.chat_probe.reset();
    // The check is about the video path by default; --audio adds the system
    // sound QoS comparison over the same impaired link, using the synthetic
    // tone and (with --play) the real WASAPI renderer.
    const bool audio_probe = options.audio;
    local.audio = audio_probe;
    local.play = audio_probe && options.play;
    local.synthetic_audio = audio_probe;
    local.audio_stream = options.audio_stream;
    local.microphone = false;
    local.microphone_recorder.reset();
    local.privacy = false;
    local.sas = false;
    local.stream_options = false;
    local.reannounce = false;
    local.resolution = 0;
    local.display_mode = false;
    local.display_switch = false;
    local.merged = false;
    local.file_upload = false;
    local.file_download = false;
    local.file_browse = false;
    local.port_forward = false;
    local.port_forward_denied = false;
    local.port_forward_local = false;
    local.terminal = false;
    local.terminal_denied = false;
    local.camera = false;
    local.camera_denied = false;
    local.transport = "udp";
    local.carrier.clear();
    local.carrier_host_id.clear();
    local.carrier_token.clear();
    local.bind = "127.0.0.1";
    local.host = "127.0.0.1";
    if (local.bitrate_kbps == 0) {
        local.bitrate_kbps = kDefaultBitrateKbps;
    }
    if (local.seconds < kMinimumSeconds) {
        local.seconds = kMinimumSeconds;
    }
    if (!local.display_set) {
        // Ask for the primary output explicitly, like the rest of verify.
        local.display_set = true;
        local.display = 0;
    }

    const uint32_t configured_bps = local.bitrate_kbps * 1000u;

    const bool keep_file = !options.save.empty();
    const std::string scratch =
        ".chast-quic-verify-netem-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
        ".bin";
    const std::string path = keep_file ? options.save : scratch;
    // Remove the scratch stream on every return path, not only the normal end.
    struct ScratchRemover {
        const std::string* path;
        ~ScratchRemover() {
            if (path != nullptr) std::remove(path->c_str());
        }
    } scratch_remover{keep_file ? nullptr : &path};

    Options receiver_options = local;
    receiver_options.save.clear();
    receiver_options.display_set = true;
    receiver_options.display = local.display;
    Options sender_options = local;
    sender_options.port = static_cast<uint16_t>(options.port + 1);

    chast_tools::netem::Options profile;
    profile.bind_address = "127.0.0.1";
    profile.forward_host = "127.0.0.1";
    profile.listen_port = options.port;
    profile.forward_port = static_cast<uint16_t>(options.port + 1);
    profile.delay_ms = delay_ms;
    profile.jitter_ms = jitter_ms;
    profile.loss_percent = loss_percent;
    profile.rate_kbps = rate_kbps;
    profile.queue_ms = kQueueMs;
    profile.degrade_at = kDegradeAt;
    profile.recover_at = kRecoverAt;
    profile.seconds = local.seconds + 30.0;
    profile.quiet = local.quiet;
    // Anchor the window to the session, not to process startup: capture and
    // encoder setup can take seconds on a loaded machine.
    profile.start_on_first_packet = true;

    chast_tools::netem::Relay relay(profile);
    std::string relay_error;
    if (!relay.start(&relay_error)) {
        std::fprintf(stderr, "weak-network relay: %s\n", relay_error.c_str());
        return 1;
    }
    bool relay_ok = false;
    std::thread relay_thread([&] { relay_ok = relay.run(); });

    std::promise<ServerReady> listening;
    std::shared_future<ServerReady> server_ready = listening.get_future().share();
    ReceiverStats received;
    std::thread receiver([&] { received = run_receiver(receiver_options, server_ready); });
    SenderStats sent;
    std::thread sender([&] { sent = run_sender(sender_options, path, &listening); });
    sender.join();
    receiver.join();
    relay.request_stop();
    relay_thread.join();
    const chast_tools::netem::RelayStats relay_stats = relay.stats();
    const chast_tools::netem::DirectionStats& to_viewer = relay_stats.host_to_viewer;
    const chast_tools::netem::DirectionStats& to_host = relay_stats.viewer_to_host;

    std::printf("---- weak-network check ----\n");
    bool failed = false;
    auto check = [&](bool condition, const char* what) {
        std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
        if (!condition) {
            failed = true;
        }
    };

    check(sent.error.empty(), "sender completed");
    if (!sent.error.empty()) {
        std::printf("     sender: %s\n", sent.error.c_str());
    }
    check(received.error.empty(), "receiver completed");
    if (!received.error.empty()) {
        std::printf("     receiver: %s\n", received.error.c_str());
    }
    check(relay_ok, "the relay ran until the session ended");
    check(!sent.fingerprint.empty() && received.peer_fingerprint == sent.fingerprint,
          "the viewer connected to the pinned server identity");
    check(received.transport == "udp", "the session ran over UDP through the relay");

    check(sent.keyframes > 0 && received.keyframes == sent.keyframes,
          "every key frame arrived");
    check(received.received == sent.encoded, "every encoded access unit arrived");
    check(received.decoded > 0, "the viewer decoded pictures through the lossy path");
    check(received.crc_errors == 0, "no video payload CRC errors over the lossy link");
    check(received.decode_errors == 0, "no video decode errors over the lossy link");
    check(received.gaps == 0, "no video sequence gaps over the reliable stream");
    check(received.protocol_errors == 0, "no video protocol violations");
    check(sent.send_errors == 0, "the host reported no send errors");

    check(sent.rtt_ms > 0.0, "the host sampled transport RTT");
    const uint32_t lowest_target = sent.abr_lowest_target;
    if (profile_overridden) {
        std::printf("     profile: custom --netem values; ABR assertions skipped\n");
    } else {
        check(sent.abr_changes > 0, "the weak link made the controller change the target");
        check(lowest_target > 0 && lowest_target < configured_bps,
              "the target dropped below the configured bitrate");
        // The controller raises the target in steps every three seconds, so a
        // run can end just after a legitimate backoff from a probe. Recovery
        // evidence is the highest target announced after the lowest one, not
        // necessarily the final sample.
        check(lowest_target > 0 &&
                  (sent.target_bitrate > lowest_target ||
                   (received.lowest_target_bitrate > 0 &&
                    received.recovered_target_bitrate > received.lowest_target_bitrate)),
              "the target recovered after the link came back");
        check(sent.target_bitrate > 0 && sent.target_bitrate < configured_bps,
              "the cut did not snap back to the configured ceiling");
        check(sent.framerate >= 15, "shared FPS recovered after the link came back");
        check(sent.resolution_changes == 0 && sent.resolution_percent == 100,
              "network adaptation preserved the selected display geometry");
        check(sent.video_receipts > 0 && sent.video_pending_ms < 1000 && sent.video_delivery_ms < 1000,
              "video application receipts resumed without retaining the weak-link backlog");
    }

    // The handshake carries the initial description, so stream_updates counts
    // only mid-session refreshes. Every applied rate decision announces once; a
    // rung that only moves the picture size adds one more, which is why the
    // upper bound includes the resolution changes.
    check(sent.stream_updates_sent >= sent.abr_changes &&
              sent.stream_updates_sent <= sent.abr_changes + sent.resolution_changes,
          "each rate decision re-announced the stream");
    // The control stream keeps only the latest StreamInfo, so back-to-back
    // announcements coalesce; what must hold is that a mid-session description
    // arrived and that the final one is the host's running description.
    check(received.stream_updates > 0, "the viewer saw the stream announcements");
    check(received.target_bitrate == sent.target_bitrate &&
              received.framerate == sent.framerate,
          "the last announcement matched the running target");
    check(received.latency.valid && received.latency.replies > 0,
          "the latency probe survived the relay");
    const double idr_transit_ms =
        rate_kbps == 0 ? 0.0
                       : static_cast<double>(received.max_keyframe_bytes) * 8.0 /
                             static_cast<double>(rate_kbps);
    constexpr double age_budget_ms = 3000.0;
    check(received.max_keyframe_bytes > 0,
          "the viewer saw a key frame through the lossy link");
    check(received.max_frame_age_ms >= 0.0 && received.max_frame_age_ms <= age_budget_ms,
          "the worst frame age stayed inside the three-second weak-link ceiling");
    // The link is clean for the last part of the run, so the age the session
    // ends on is the recovery evidence; the worst sample alone cannot tell a
    // drained queue from a permanently backed-up one.
    check(received.last_frame_age_ms >= 0.0 && received.last_frame_age_ms <= 300.0,
          "the frame age settled once the link came back");

    check(to_viewer.received > 0 && to_viewer.forwarded > 0,
          "video datagrams crossed the relay");
    const bool link_has_impairment = delay_ms > 0.0 || jitter_ms > 0.0 ||
                                     loss_percent > 0.0 || rate_kbps > 0;
    if (link_has_impairment) {
        check(to_viewer.loss_drops + to_viewer.queue_drops > 0,
              "the relay dropped video datagrams while the link was impaired");
    } else {
        check(to_viewer.loss_drops == 0 && to_viewer.queue_drops == 0 &&
                  to_host.loss_drops == 0 && to_host.queue_drops == 0,
              "an unimpeded relay did not drop datagrams");
    }
    check(to_viewer.send_errors == 0 && to_host.send_errors == 0,
          "the relay forwarded without socket errors");
    check(to_host.received > 0, "the viewer's own traffic crossed the relay");

    // The receiver rebuilds its decoder at a resolution switch, so a few units
    // can arrive before the new key frame and are counted as skipped, not as
    // errors. The offline replay only has to prove the saved stream itself is
    // well formed and complete.
    const StreamDigest replay =
        sent.codec == chast::VideoCodec::Vp9
            ? digest_unit_list(received.replay_units, sent.codec, sent.chroma)
            : digest_saved_stream(path, sent.codec);
    if (!replay.error.empty()) {
        std::printf("     replay: %s\n", replay.error.c_str());
    }
    check(replay.error.empty(), "the sent stream can be replayed offline");
    check(replay.units == sent.encoded,
          "offline replay covers the sent access units");
    check(replay.decoded > 0, "offline decode produced pictures");

    if (audio_probe) {
        std::printf("     audio reorder wait: %u ms\n", local.audio_reorder_wait_ms);
        check(sent.audio_announced && received.audio_announced,
              "both ends announced system audio for the weak-link probe");
        if (local.audio_stream) {
            check(!received.audio_datagram,
                  "the viewer's opt-out kept audio on the reliable stream");
        } else {
            check(received.audio_datagram, "the host chose the datagram audio transport");
        }
        check(sent.audio_packets > 0 && received.audio_received > 0,
              "audio packets crossed the weak link");
        check(received.audio_crc_errors == 0 && received.audio_decode_errors == 0 &&
                  received.audio_protocol_errors == 0,
              "loss never turned into audio CRC, decode or protocol errors");
        check(received.audio_finished, "the audio stream ended with a FIN");
        const uint64_t audio_lost = sent.audio_packets > received.audio_received
                                        ? sent.audio_packets - received.audio_received
                                        : 0;
        if (received.audio_datagram) {
            check(audio_lost * 10 <= sent.audio_packets,
                  "datagram audio stayed within 10% packet loss");
        } else {
            check(received.audio_received == sent.audio_packets,
                  "the reliable stream delivered every audio packet");
        }
        check(received.audio_concealed <= received.audio_missing,
              "concealment never filled more frames than the sequence gaps");
        const double lost_share =
            sent.audio_packets == 0
                ? 0.0
                : 100.0 * static_cast<double>(audio_lost) /
                      static_cast<double>(sent.audio_packets);
        std::printf("     audio: transport=%s sent %llu, received %llu (%.2f%% loss), "
                    "gaps %llu, reordered %llu, missing %llu, concealed %llu, "
                    "host drops %llu (capture %llu, send %llu), stale %llu, decoded %.2f s\n",
                    received.audio_datagram ? "datagram" : "stream",
                    static_cast<unsigned long long>(sent.audio_packets),
                    static_cast<unsigned long long>(received.audio_received), lost_share,
                    static_cast<unsigned long long>(received.audio_gaps),
                    static_cast<unsigned long long>(received.audio_reordered),
                    static_cast<unsigned long long>(received.audio_missing),
                    static_cast<unsigned long long>(received.audio_concealed),
                    static_cast<unsigned long long>(sent.audio_dropped),
                    static_cast<unsigned long long>(sent.audio_capture_dropped),
                    static_cast<unsigned long long>(sent.audio_send_dropped),
                    static_cast<unsigned long long>(sent.audio_stale_dropped),
                    received.audio_seconds);
        std::printf("     audio sender: max submit gap %llu ms, max capture-to-submit age %llu ms\n",
                    static_cast<unsigned long long>(sent.audio_max_submit_gap_ms),
                    static_cast<unsigned long long>(sent.audio_max_capture_age_ms));
        std::printf("     audio MsQuic queue: framed %llu, submit-to-frame avg %.2f ms, "
                    "max %.2f ms, over 100 ms %llu, pending %zu\n",
                    static_cast<unsigned long long>(sent.audio_datagrams_framed),
                    sent.audio_datagrams_framed == 0 ? 0.0 :
                        static_cast<double>(sent.audio_datagram_submit_to_framed_us) /
                            sent.audio_datagrams_framed / 1000.0,
                    static_cast<double>(sent.audio_datagram_max_submit_to_framed_us) /
                        1000.0,
                    static_cast<unsigned long long>(
                        sent.audio_datagram_submit_to_framed_over_100ms),
                    sent.audio_datagrams_pending);
        for (const auto& gap : received.audio_receive.recent_long_gaps) {
            const double at_ms = static_cast<double>(
                static_cast<int64_t>(gap.arrival_steady_us) - probe_start_steady_us) / 1000.0;
            std::printf("     audio-gap: t=%.1f ms gap=%.1f ms seq=%llu->%llu capture=%llu\n",
                        at_ms, static_cast<double>(gap.gap_us) / 1000.0,
                        static_cast<unsigned long long>(gap.previous_sequence),
                        static_cast<unsigned long long>(gap.sequence),
                        static_cast<unsigned long long>(gap.capture_ms));
        }
        if (local.audio_playout_trace) {
            const auto relative_ms = [&](uint64_t steady_us) {
                if (steady_us == 0) return -1.0;
                return static_cast<double>(
                    static_cast<int64_t>(steady_us) - probe_start_steady_us) / 1000.0;
            };
            for (const chast::AudioTimingEvent& event : received.audio_timing_events) {
                const char* kind = "unknown";
                switch (event.kind) {
                    case chast::AudioTimingEventKind::LateDrop: kind = "late-drop"; break;
                    case chast::AudioTimingEventKind::FirstWrite: kind = "first-write"; break;
                    case chast::AudioTimingEventKind::DeviceGap: kind = "device-gap"; break;
                    case chast::AudioTimingEventKind::StallReanchor:
                        kind = "stall-reanchor";
                        break;
                }
                const double target_ms = event.target_steady_us == 0
                    ? -1.0
                    : static_cast<double>(event.target_steady_us - probe_start_steady_us) /
                          1000.0;
                std::printf("     audio-playout-event kind=%s seq=%llu capture=%llu "
                            "revealed-by=%llu concealed=%u rx=%.1f reorder=%.1f "
                            "queue=%.1f event=%.1f target=%.1f "
                            "late=%.1f gap=%.1f shift=%+.1f pending=%llu ms/%llu blocks\n",
                            kind, static_cast<unsigned long long>(event.sequence),
                            static_cast<unsigned long long>(event.capture_ms),
                            static_cast<unsigned long long>(event.revealed_by_sequence),
                            event.concealed ? 1u : 0u,
                            relative_ms(event.received_steady_us),
                            relative_ms(event.reordered_steady_us),
                            relative_ms(event.queued_steady_us),
                            relative_ms(event.event_steady_us), target_ms,
                            static_cast<double>(event.lateness_us) / 1000.0,
                            static_cast<double>(event.endpoint_gap_us) / 1000.0,
                            static_cast<double>(event.timeline_shift_us) / 1000.0,
                            static_cast<unsigned long long>(event.queued_audio_ms),
                            static_cast<unsigned long long>(event.queued_blocks));
            }
        }
        if (local.play) {
            check(received.audio_player_error.empty() && received.audio_played > 0,
                  "the WASAPI player rendered the weak-link audio");
            std::printf("     audio playback: played %llu, underruns %llu, "
                        "starved %llu ms, late-accepted %llu, dropped %llu "
                        "(re-anchor %llu blocks/%llu ms), "
                        "buffer %u ms (endpoint %u ms), slack %+lld..%+lld avg %+.1f ms, "
                        "jit %u ms (+%llu/-%llu), av-skew %+.1f ms\n",
                        static_cast<unsigned long long>(received.audio_played),
                        static_cast<unsigned long long>(received.audio_underruns),
                        static_cast<unsigned long long>(received.audio_starved_ms),
                        static_cast<unsigned long long>(received.audio_tolerated_late_blocks),
                        static_cast<unsigned long long>(received.audio_player_drops),
                        static_cast<unsigned long long>(
                            received.audio_reanchor_dropped_blocks),
                        static_cast<unsigned long long>(
                            received.audio_reanchor_dropped_ms),
                        received.audio_buffer_ms,
                        received.audio_endpoint_buffer_ms,
                        static_cast<long long>(received.audio_slack_min_ms),
                        static_cast<long long>(received.audio_slack_max_ms),
                        received.audio_slack_avg_ms,
                        received.audio_jitter_ms,
                        static_cast<unsigned long long>(received.audio_jitter_raises),
                        static_cast<unsigned long long>(received.audio_jitter_decays),
                        received.av_skew_ms);
            std::printf("     audio arrival: max gap %.1f ms, gaps over 100 ms %llu, "
                        "receive queue peak %zu, max residence %.1f ms, "
                        "device max gap %llu ms\n",
                        static_cast<double>(received.audio_receive.max_arrival_gap_us) / 1000.0,
                        static_cast<unsigned long long>(received.audio_receive.arrival_gaps_over_100ms),
                        received.audio_receive.peak_queued,
                        static_cast<double>(received.audio_receive.max_residence_us) / 1000.0,
                        static_cast<unsigned long long>(received.audio_device_max_gap_ms));
        }
    }

    std::printf("     link: configured %u, final %u, lowest %u, recovered %u kbps, "
                "%llu change(s), %u%% picture, %u fps at the end\n",
                configured_bps / 1000u, sent.target_bitrate / 1000u, lowest_target / 1000u,
                (std::max)(sent.target_bitrate, received.recovered_target_bitrate) / 1000u,
                static_cast<unsigned long long>(sent.abr_changes),
                sent.resolution_percent, sent.framerate);
    std::printf("     frames: sent %llu, received %llu, decoded %llu, keyframes %llu, "
                "max frame age %.0f ms, stream updates %llu sent/%llu received\n",
                static_cast<unsigned long long>(sent.encoded),
                static_cast<unsigned long long>(received.received),
                static_cast<unsigned long long>(received.decoded),
                static_cast<unsigned long long>(received.keyframes),
                received.max_frame_age_ms,
                static_cast<unsigned long long>(sent.stream_updates_sent),
                static_cast<unsigned long long>(received.stream_updates));
    std::printf("     frame age: worst %.0f ms of a %.0f ms budget ("
                "%.0f ms key-frame transit of %llu bytes over %u kbps, %.0f ms relay queue = "
                "%.0f kB), settled at %.0f ms\n",
                received.max_frame_age_ms, age_budget_ms, idr_transit_ms,
                static_cast<unsigned long long>(received.max_keyframe_bytes), rate_kbps,
                kQueueMs, static_cast<double>(rate_kbps) * kQueueMs / 8000.0,
                received.last_frame_age_ms);
    std::printf("     video receipts: %llu, last delivery %.0f ms, pending %.0f ms\n",
                static_cast<unsigned long long>(sent.video_receipts), sent.video_delivery_ms,
                sent.video_pending_ms);
    std::printf("     IDR StreamSendComplete: completed %llu, canceled %llu\n",
                static_cast<unsigned long long>(sent.video_idr_send.completed),
                static_cast<unsigned long long>(sent.video_idr_send.canceled));
    for (const auto& sample : sent.video_idr_send.recent) {
        const auto arrival = std::find_if(
            received.idr_arrivals.begin(), received.idr_arrivals.end(),
            [&](const IdrArrivalSample& candidate) {
                return candidate.sequence == sample.sequence;
            });
        const double submit_ms = static_cast<double>(
            static_cast<int64_t>(sample.submit_steady_us) - probe_start_steady_us) / 1000.0;
        const double complete_ms = static_cast<double>(
            static_cast<int64_t>(sample.complete_steady_us) - probe_start_steady_us) / 1000.0;
        const double receive_ms = arrival == received.idr_arrivals.end()
            ? -1.0
            : static_cast<double>(static_cast<int64_t>(arrival->arrival_steady_us) -
                                  probe_start_steady_us) / 1000.0;
        const double submit_to_receive_ms = arrival == received.idr_arrivals.end()
            ? -1.0
            : static_cast<double>(static_cast<int64_t>(arrival->arrival_steady_us) -
                                  static_cast<int64_t>(sample.submit_steady_us)) / 1000.0;
        std::printf("     IDR: seq=%llu bytes=%llu submit=%.1f ms StreamSendComplete=%.1f ms "
                    "(+%.1f ms) viewer-receive=%.1f ms submit-to-receive=%.1f ms\n",
                    static_cast<unsigned long long>(sample.sequence),
                    static_cast<unsigned long long>(sample.payload_bytes), submit_ms,
                    complete_ms,
                    static_cast<double>(sample.submit_to_complete_us) / 1000.0,
                    receive_ms, submit_to_receive_ms);
    }
    std::printf("     event times use this single host's steady clock; not cross-machine comparable\n");
    std::printf("     relay: host->viewer rx=%llu fwd=%llu loss=%llu qdrop=%llu "
                "maxq=%.0f ms | viewer->host rx=%llu loss=%llu qdrop=%llu\n",
                static_cast<unsigned long long>(to_viewer.received),
                static_cast<unsigned long long>(to_viewer.forwarded),
                static_cast<unsigned long long>(to_viewer.loss_drops),
                static_cast<unsigned long long>(to_viewer.queue_drops), to_viewer.max_queue_ms,
                static_cast<unsigned long long>(to_host.received),
                static_cast<unsigned long long>(to_host.loss_drops),
                static_cast<unsigned long long>(to_host.queue_drops));

    if (!keep_file) {
        std::remove(path.c_str());
    } else {
        std::printf("saved the sent stream to %s\n", path.c_str());
    }

    if (failed) {
        std::printf("QUIC weak-network FAILED\n");
        return 1;
    }
    std::printf("QUIC weak-network PASSED: %llu access units, lowest %u kbps, "
                "%llu ABR change(s), max frame age %.0f ms\n",
                static_cast<unsigned long long>(sent.encoded), lowest_target / 1000u,
                static_cast<unsigned long long>(sent.abr_changes),
                received.max_frame_age_ms);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--test-microphone-reference")
        return test_microphone_render_reference();
    if (argc == 2 && std::string(argv[1]) == "--test-weak-link-budget")
        return test_weak_link_frame_age_budget();
    chast::enable_physical_desktop_coordinates();
    chast_tools::install_crash_handler();
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Options options;
    if (!parse_args(argc, argv, options)) {
        return 2;
    }
    if (options.token_auto) {
        options.token = generate_token();
        options.token_auto = false;
    }

    if (options.mode == "serve") {
        const SenderStats stats = run_sender(options, options.save, nullptr);
        if (!stats.error.empty()) {
            std::fprintf(stderr, "chast-quic serve: %s\n", stats.error.c_str());
        }
        return stats.ok || stats.peer_left ? 0 : 1;
    }
    if (options.mode == "connect") {
        const ReceiverStats stats = run_receiver(options, {});
        if (!stats.error.empty()) {
            std::fprintf(stderr, "chast-quic connect: %s\n", stats.error.c_str());
        }
        return stats.ok ? 0 : 1;
    }
    if (options.netem) {
        return run_weak_network(options);
    }
    return run_verify(options);
}
