// Pure-logic checks for the wire format: no GPU, no network.

#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

#include "chast/clipboard.h"
#include "chast/identity.h"
#include "chast/input.h"
#include "chast/png.h"
#include "chast/protocol.h"
#include "test_workdir.h"

namespace {

int failures = 0;

void check(bool condition, const char* what) {
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
    std::fflush(stdout);
    if (!condition) {
        ++failures;
    }
}

// The parsers take the payload; the makers return the whole control message.
std::vector<uint8_t> payload_of(const std::vector<uint8_t>& message) {
    return std::vector<uint8_t>(message.begin() + chast::kControlHeaderSize, message.end());
}

uint32_t clipboard_test_crc(const uint8_t* data, size_t size) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> values{};
        for (uint32_t n = 0; n < values.size(); ++n) {
            uint32_t value = n;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value & 1) != 0 ? 0xEDB88320u ^ (value >> 1) : value >> 1;
            }
            values[n] = value;
        }
        return values;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

void test_elevation() {
    using namespace chast;
    uint32_t id = 0;
    ElevationState state;
    std::string error;
    check(make_elevation_request(0).empty(), "elevation rejects zero request id");
    auto bytes = payload_of(make_elevation_request(42));
    check(parse_elevation_request(bytes, id, &error) && id == 42, "elevation request round trip");
    bytes.push_back(0);
    check(!parse_elevation_request(bytes, id, &error), "elevation request rejects trailing bytes");
    for (const auto code : {ElevationCode::Available, ElevationCode::Elevated, ElevationCode::Pending,
                            ElevationCode::Restarting, ElevationCode::Cancelled, ElevationCode::Denied,
                            ElevationCode::Busy, ElevationCode::Failed,
                            ElevationCode::HelperReady}) {
        bytes = payload_of(make_elevation_state({0, code, {}}));
        check(parse_elevation_state(bytes, state, &error) && state.request_id == 0 && state.code == code,
              "unsolicited elevation state allows an empty reason");
    }
    bytes = payload_of(make_elevation_state({42, ElevationCode::Failed, "本地取消"}));
    check(parse_elevation_state(bytes, state, &error) && state.request_id == 42 && state.reason == "本地取消",
          "elevation state preserves correlation and UTF-8");
    bytes[4] = 255;
    check(!parse_elevation_state(bytes, state, &error), "elevation rejects unknown states");
    bytes = payload_of(make_elevation_state({42, ElevationCode::Failed, "x"}));
    bytes.back() = 0;
    check(!parse_elevation_state(bytes, state, &error), "elevation reason rejects NUL");
    bytes.back() = 0xff;
    check(!parse_elevation_state(bytes, state, &error), "elevation reason rejects invalid UTF-8");
}

void test_hello() {
    std::string error;
    auto parses_hello = [&](const std::vector<uint8_t>& payload,
                            chast::ClientHello& hello) {
        return chast::parse_hello(payload, hello, &error);
    };
    auto rejects_hello = [&](const std::vector<uint8_t>& payload, const char* what) {
        chast::ClientHello hello;
        check(!parses_hello(payload, hello), what);
    };

    chast::ClientHello sent;
    chast::ClientHello got;
    check(parses_hello(payload_of(chast::make_hello(sent)), got), "Hello round-trips");
    check(got.display == chast::kDisplayAuto, "Hello defaults to the server's display");
    check(got.access_token.empty(), "Hello without a token carries an empty one");
    check(got.password.empty(), "Hello without a password carries an empty one");
    check(got.requested_permissions == chast::kPermissionAll,
          "Hello requests every permission by default");

    sent.display = 3;
    check(parses_hello(payload_of(chast::make_hello(sent)), got) && got.display == 3,
          "Hello keeps an explicit display index");

    sent.display = chast::kDisplayAll;
    check(parses_hello(payload_of(chast::make_hello(sent)), got) &&
              got.display == chast::kDisplayAll,
          "Hello accepts the merged display sentinel");

    sent.access_token = "correct horse battery staple";
    sent.password = "hunter2";
    sent.requested_permissions = chast::kPermissionInput | chast::kPermissionAudio;
    sent.device_key.assign(72, 0x11);
    sent.device_platform = static_cast<uint8_t>(chast::DevicePlatform::Windows);
    sent.device_name = "viewer-pc";
    for (size_t i = 0; i < sent.nonce.size(); ++i) {
        sent.nonce[i] = static_cast<uint8_t>(i * 7);
    }
    sent.unix_seconds = 1700000000;
    sent.auth_flags = chast::kAuthFlagSigned;
    sent.signature.assign(64, 0x22);
    sent.totp = "123456";
    sent.audit_ref = "00112233aabbccdd";
    check(parses_hello(payload_of(chast::make_hello(sent)), got) &&
              got.access_token == sent.access_token &&
              got.password == sent.password &&
              got.requested_permissions == sent.requested_permissions &&
              got.device_key == sent.device_key &&
              got.device_platform == sent.device_platform &&
              got.device_name == sent.device_name &&
              got.nonce == sent.nonce &&
              got.unix_seconds == sent.unix_seconds &&
              got.auth_flags == sent.auth_flags &&
              got.signature == sent.signature && got.totp == sent.totp &&
              got.audit_ref == sent.audit_ref &&
              got.mode == chast::SessionMode::Desktop,
          "Hello round-trips the v13 authentication fields, v25 audit reference and "
          "v32 desktop mode");

    sent.mode = chast::SessionMode::FileTransfer;
    check(parses_hello(payload_of(chast::make_hello(sent)), got) &&
              got.mode == chast::SessionMode::FileTransfer,
          "Hello round-trips the v32 file-transfer session mode");
    for (chast::SessionMode mode : {chast::SessionMode::Terminal, chast::SessionMode::Camera,
                                    chast::SessionMode::PortForward}) {
        sent.mode = mode;
        check(parses_hello(payload_of(chast::make_hello(sent)), got) && got.mode == mode,
              "Hello round-trips the v41 terminal, camera and port-forward modes");
    }
    sent.mode = chast::SessionMode::Desktop;

    sent.capabilities = chast::kClientCapabilityAudioDatagram;
    check(parses_hello(payload_of(chast::make_hello(sent)), got) &&
              got.capabilities == chast::kClientCapabilityAudioDatagram,
          "Hello round-trips the v35 datagram-audio capability");
    sent.capabilities = 0;
    sent.decoding_codecs = chast::kVideoCodecH264 | chast::kVideoCodecHevc;
    check(parses_hello(payload_of(chast::make_hello(sent)), got) &&
              got.decoding_codecs == sent.decoding_codecs,
          "Hello carries the receiver's actual video decoding formats");
    auto no_decoder = sent;
    no_decoder.mode = chast::SessionMode::Desktop;
    no_decoder.decoding_codecs = 0;
    rejects_hello(payload_of(chast::make_hello(no_decoder)), "desktop Hello without a decoder is rejected");
    no_decoder.mode = chast::SessionMode::FileTransfer;
    check(parses_hello(payload_of(chast::make_hello(no_decoder)), got),
          "file-only Hello does not require a video decoder");
    no_decoder.decoding_codecs = 0x80;
    rejects_hello(payload_of(chast::make_hello(no_decoder)), "unknown decoding capabilities are rejected");
    sent.decoding_codecs = chast::kVideoCodecAll;
    for (auto preference : {chast::StreamCodecPreference::Auto, chast::StreamCodecPreference::H264,
                           chast::StreamCodecPreference::Hevc, chast::StreamCodecPreference::Av1, chast::StreamCodecPreference::Vp9}) {
        sent.codec_preference = preference;
        check(parses_hello(payload_of(chast::make_hello(sent)), got) && got.codec_preference == preference,
              "Hello round-trips initial global codec preference");
    }
    sent.codec_preference = static_cast<chast::StreamCodecPreference>(5);
    rejects_hello(payload_of(chast::make_hello(sent)), "unknown initial codec preference is rejected");
    sent.codec_preference = chast::StreamCodecPreference::Auto;

    sent.decoding_444 = chast::kVideoCodecVp9;
    sent.prefer_chroma = chast::VideoChroma::Yuv444;
    check(parses_hello(payload_of(chast::make_hello(sent)), got) &&
          got.decoding_444 == chast::kVideoCodecVp9 && got.prefer_chroma == chast::VideoChroma::Yuv444,
          "Hello carries independent full-chroma capability and preference");
    auto invalid_chroma = sent;
    invalid_chroma.decoding_codecs = chast::kVideoCodecH264;
    rejects_hello(payload_of(chast::make_hello(invalid_chroma)), "444 must be a subset of decoder capabilities");
    sent.decoding_444 = 0; sent.prefer_chroma = chast::VideoChroma::Yuv420;
    sent.access_token.clear();
    sent.password.clear();
    sent.device_key.clear();
    sent.signature.clear();
    sent.auth_flags = 0;
    sent.totp.clear();
    sent.device_name.clear();
    sent.unix_seconds = 0;
    sent.audit_ref.clear();

    rejects_hello(std::vector<uint8_t>(4), "short Hello is rejected");
    std::vector<uint8_t> bad_display = payload_of(chast::make_hello(sent));
    bad_display[2] = static_cast<uint8_t>(chast::kMaxDisplayCount);
    bad_display[3] = 0;
    rejects_hello(bad_display, "Hello with a display index past the limit is rejected");

    std::vector<uint8_t> old_version = payload_of(chast::make_hello(sent));
    old_version[0] = static_cast<uint8_t>(chast::kProtocolVersion - 1);
    old_version[1] = 0;
    rejects_hello(old_version, "Hello from another protocol version is rejected");

    std::vector<uint8_t> long_token = payload_of(chast::make_hello(sent));
    long_token[4] = static_cast<uint8_t>(chast::kMaxAccessTokenLength + 1);
    long_token[5] = 0;
    rejects_hello(long_token, "Hello with an oversized token length is rejected");

    std::vector<uint8_t> truncated_token = payload_of(chast::make_hello(sent));
    truncated_token[4] = 3;  // claims three bytes that belong to later fields
    truncated_token[5] = 0;
    rejects_hello(truncated_token,
                  "Hello whose token length disagrees with the payload is rejected");

    std::vector<uint8_t> long_password = payload_of(chast::make_hello(sent));
    long_password[6] = static_cast<uint8_t>(chast::kMaxPasswordLength + 1);
    long_password[7] = 0;
    rejects_hello(long_password, "Hello with an oversized password is rejected");

    chast::ClientHello plain;
    std::vector<uint8_t> unknown_permissions = payload_of(chast::make_hello(plain));
    // Version, display and the empty token/password lengths fill the first
    // eight bytes; the mask is the little-endian u32 that follows. Bit 6 is
    // still reserved, so it is a bit the protocol does not define.
    unknown_permissions[8] = 0x40;
    unknown_permissions[9] = 0x00;
    unknown_permissions[10] = 0x00;
    unknown_permissions[11] = 0x00;
    rejects_hello(unknown_permissions, "Hello requesting unknown permissions is rejected");

    std::vector<uint8_t> trailing = payload_of(chast::make_hello(sent));
    trailing.push_back(0xFF);
    rejects_hello(trailing, "Hello with trailing bytes is rejected");

    chast::ClientHello unsigned_claim = sent;
    unsigned_claim.auth_flags = chast::kAuthFlagSigned;
    rejects_hello(payload_of(chast::make_hello(unsigned_claim)),
                  "Hello that claims a signature but carries none is rejected");
    chast::ClientHello trust_claim = sent;
    trust_claim.auth_flags = chast::kAuthFlagTrustDevice;
    trust_claim.device_key.assign(72, 0x11);
    rejects_hello(payload_of(chast::make_hello(trust_claim)),
                  "Hello that asks for trust without a signature is rejected");
    chast::ClientHello bad_totp = sent;
    bad_totp.totp = "12ab56";
    rejects_hello(payload_of(chast::make_hello(bad_totp)),
                  "Hello with a non-numeric TOTP code is rejected");
    chast::ClientHello short_ref = sent;
    short_ref.audit_ref = "abcd";
    rejects_hello(payload_of(chast::make_hello(short_ref)),
                  "Hello with a short audit reference is rejected");
    chast::ClientHello upper_ref = sent;
    upper_ref.audit_ref = "00112233AABBCCDD";
    rejects_hello(payload_of(chast::make_hello(upper_ref)),
                  "Hello with a non-canonical audit reference is rejected");
    std::vector<uint8_t> unknown_mode = payload_of(chast::make_hello(sent));
    unknown_mode[unknown_mode.size() - 10] = 7;
    rejects_hello(unknown_mode, "Hello with an unknown session mode is rejected");
    std::vector<uint8_t> unknown_capability = payload_of(chast::make_hello(sent));
    unknown_capability[unknown_capability.size() - 9] = 0x80;
    rejects_hello(unknown_capability, "Hello with an unknown client capability is rejected");

    chast::ClientHello ticket_hello = sent;
    ticket_hello.access_ticket.assign(200, 0x5a);
    ticket_hello.ticket_proof.assign(chast::kTicketProofSize, 0x6b);
    check(parses_hello(payload_of(chast::make_hello(ticket_hello)), got) &&
              got.access_ticket == ticket_hello.access_ticket &&
              got.ticket_proof == ticket_hello.ticket_proof,
          "Hello round-trips the v62 access ticket and possession proof");
    chast::ClientHello ticket_only = sent;
    ticket_only.access_ticket.assign(10, 1);
    rejects_hello(payload_of(chast::make_hello(ticket_only)),
                  "Hello with a ticket but no possession proof is rejected");
    chast::ClientHello proof_only = sent;
    proof_only.ticket_proof.assign(chast::kTicketProofSize, 1);
    rejects_hello(payload_of(chast::make_hello(proof_only)),
                  "Hello with a possession proof but no ticket is rejected");
    chast::ClientHello long_proof = sent;
    long_proof.access_ticket.assign(16, 0x11);
    long_proof.ticket_proof.assign(chast::kTicketProofSize + 16, 0x22);
    check(parses_hello(payload_of(chast::make_hello(long_proof)), got) &&
              got.ticket_proof.size() == chast::kTicketProofSize,
          "Hello truncates an over-long possession proof");

    chast::ClientHello long_name = sent;
    long_name.device_name.assign(chast::kMaxDeviceNameLength - 1, 'a');
    long_name.device_name += "\xC3\xA9";  // two bytes straddling the limit
    check(parses_hello(payload_of(chast::make_hello(long_name)), got) &&
              got.device_name == std::string(chast::kMaxDeviceNameLength - 1, 'a'),
          "Hello truncates an over-long device name on the UTF-8 boundary");
    chast::ClientHello invalid_name = sent;
    invalid_name.device_name = "bad\xFFname";
    check(parses_hello(payload_of(chast::make_hello(invalid_name)), got) &&
              got.device_name.empty(),
          "Hello drops a device name that is not UTF-8 instead of emitting it");
}

void test_auth_challenge() {
    std::array<uint8_t, chast::kTicketProofHostNonceSize> nonce{};
    for (size_t i = 0; i < nonce.size(); ++i) {
        nonce[i] = static_cast<uint8_t>(i * 3 + 1);
    }
    const std::vector<uint8_t> payload = payload_of(chast::make_auth_challenge(nonce));
    check(payload.size() == chast::kTicketProofHostNonceSize,
          "AuthChallenge carries exactly 32 bytes");
    std::array<uint8_t, chast::kTicketProofHostNonceSize> got{};
    std::string error;
    check(chast::parse_auth_challenge(payload, got, &error) && got == nonce,
          "AuthChallenge round-trips the host nonce");
    check(!chast::parse_auth_challenge(std::vector<uint8_t>(31, 0), got, &error),
          "AuthChallenge of 31 bytes is rejected");
    check(!chast::parse_auth_challenge(std::vector<uint8_t>(33, 0), got, &error),
          "AuthChallenge of 33 bytes is rejected");
}

void test_access_denied() {
    chast::AccessDenial code = chast::AccessDenial::InvalidToken;
    std::string reason;
    std::string error;
    check(chast::parse_access_denied(
              payload_of(chast::make_access_denied(chast::AccessDenial::TokenUsed,
                                                   "the token was already used")),
              code, reason, &error) &&
              code == chast::AccessDenial::TokenUsed &&
              reason == "the token was already used",
          "AccessDenied round-trips its code and reason");

    check(chast::parse_access_denied(
              payload_of(chast::make_access_denied(chast::AccessDenial::Declined, "")), code,
              reason, &error) &&
              code == chast::AccessDenial::Declined && reason.empty(),
          "AccessDenied may carry an empty reason");

    std::vector<uint8_t> unknown_code =
        payload_of(chast::make_access_denied(chast::AccessDenial::Declined, "no"));
    unknown_code[0] = 0;
    check(!chast::parse_access_denied(unknown_code, code, reason, &error),
          "AccessDenied with an unknown code is rejected");

    std::vector<uint8_t> long_reason = payload_of(
        chast::make_access_denied(chast::AccessDenial::Declined, "short"));
    long_reason[1] = static_cast<uint8_t>(chast::kMaxAccessDenialReason + 1);
    long_reason[2] = static_cast<uint8_t>((chast::kMaxAccessDenialReason + 1) >> 8);
    check(!chast::parse_access_denied(long_reason, code, reason, &error),
          "AccessDenied whose reason length disagrees with the payload is rejected");

    check(!chast::parse_access_denied(std::vector<uint8_t>(2), code, reason, &error),
          "short AccessDenied is rejected");

    std::vector<uint8_t> invalid_reason =
        payload_of(chast::make_access_denied(chast::AccessDenial::Declined, "ab"));
    invalid_reason.back() = 0xFF;
    check(!chast::parse_access_denied(invalid_reason, code, reason, &error),
          "AccessDenied with a non-UTF-8 reason is rejected");
    check(chast::parse_access_denied(
              payload_of(chast::make_access_denied(chast::AccessDenial::Declined, "bad\xFF")),
              code, reason, &error) &&
              reason.empty(),
          "the AccessDenied maker drops a reason that is not UTF-8");
}

void test_ticket_renew() {
    std::vector<uint8_t> ticket(300, 0x2a);
    std::vector<uint8_t> proof(chast::kTicketProofSize, 0x3b);
    chast::TicketRenewRequest request;
    std::string error;
    const std::vector<uint8_t> payload =
        payload_of(chast::make_ticket_renew(ticket, proof));
    check(chast::parse_ticket_renew(payload, request, &error) &&
              request.signed_ticket == ticket && request.proof == proof,
          "TicketRenew round-trips its ticket and proof");
    check(!chast::parse_ticket_renew({}, request, &error),
          "an empty TicketRenew is rejected");
    check(!chast::parse_ticket_renew(payload_of(chast::make_ticket_renew(ticket, {})),
                                     request, &error),
          "TicketRenew without a full possession proof is rejected");
    check(!chast::parse_ticket_renew(payload_of(chast::make_ticket_renew({}, proof)),
                                     request, &error),
          "TicketRenew without a ticket is rejected");
    std::vector<uint8_t> trailing = payload;
    trailing.push_back(0);
    check(!chast::parse_ticket_renew(trailing, request, &error),
          "TicketRenew with trailing bytes is rejected");

    chast::TicketRenewResult sent;
    sent.code = chast::TicketRenewCode::Accepted;
    sent.expires_at = 1893456000;
    sent.permissions = chast::kPermissionFileTransfer | chast::kPermissionInput;
    sent.reason = "renewed";
    chast::TicketRenewResult got;
    check(chast::parse_ticket_renew_result(
              payload_of(chast::make_ticket_renew_result(sent)), got, &error) &&
              got.code == sent.code && got.expires_at == sent.expires_at &&
              got.permissions == sent.permissions && got.reason == sent.reason,
          "TicketRenewResult round-trips its lease");

    chast::TicketRenewResult refused;
    refused.code = chast::TicketRenewCode::Refused;
    refused.reason = "the account was disabled";
    // The maker clears lease fields on a refusal.
    refused.expires_at = 1893456000;
    refused.permissions = chast::kPermissionAll;
    check(chast::parse_ticket_renew_result(
              payload_of(chast::make_ticket_renew_result(refused)), got, &error) &&
              got.code == chast::TicketRenewCode::Refused && got.expires_at == 0 &&
              got.permissions == 0 && got.reason == refused.reason,
          "a refused TicketRenewResult carries no lease");

    std::vector<uint8_t> unknown_code =
        payload_of(chast::make_ticket_renew_result(sent));
    unknown_code[0] = 2;
    check(!chast::parse_ticket_renew_result(unknown_code, got, &error),
          "TicketRenewResult with an unknown code is rejected");
    std::vector<uint8_t> accepted_no_expiry =
        payload_of(chast::make_ticket_renew_result(refused));
    accepted_no_expiry[0] = 0;
    check(!chast::parse_ticket_renew_result(accepted_no_expiry, got, &error),
          "an accepted TicketRenewResult without an expiry is rejected");
    std::vector<uint8_t> lease_on_refusal =
        payload_of(chast::make_ticket_renew_result(sent));
    lease_on_refusal[0] = 1;
    check(!chast::parse_ticket_renew_result(lease_on_refusal, got, &error),
          "a refused TicketRenewResult carrying a lease is rejected");
}

void test_show_cursor() {
    chast::ShowCursorHint sent;
    sent.x = -1920;
    sent.y = 1080;
    sent.visible = true;
    chast::ShowCursorHint got;
    std::string error;
    const std::vector<uint8_t> message = chast::make_show_cursor(sent);
    check(message[6] == static_cast<uint8_t>(chast::ControlType::ShowCursor),
          "ShowCursor uses its own control type");
    check(chast::parse_show_cursor(payload_of(message), got, &error) && got.x == sent.x &&
              got.y == sent.y && got.visible,
          "ShowCursor round-trips negative coordinates");
    sent.visible = false;
    sent.x = 0;
    sent.y = 0;
    check(chast::parse_show_cursor(payload_of(chast::make_show_cursor(sent)), got, &error) &&
              got.x == 0 && got.y == 0 && !got.visible,
          "ShowCursor round-trips a hidden hint");
    check(!chast::parse_show_cursor({}, got, &error), "an empty ShowCursor is rejected");
    const std::vector<uint8_t> payload = payload_of(message);
    check(!chast::parse_show_cursor(
              std::vector<uint8_t>(payload.begin(), payload.end() - 1), got, &error),
          "a truncated ShowCursor is rejected");
    std::vector<uint8_t> trailing = payload;
    trailing.push_back(0);
    check(!chast::parse_show_cursor(trailing, got, &error),
          "ShowCursor with trailing bytes is rejected");
    sent.visible = true;
    sent.x = 40;
    sent.y = 50;
    sent.pressed = true;
    check(chast::parse_show_cursor(payload_of(chast::make_show_cursor(sent)), got, &error) &&
              got.pressed && got.visible && got.x == 40,
          "ShowCursor round-trips a pressed hint");
    sent.pressed = false;
    check(chast::parse_show_cursor(payload_of(chast::make_show_cursor(sent)), got, &error) &&
              !got.pressed,
          "ShowCursor round-trips a press that already ended");
    std::vector<uint8_t> pressed_hidden = payload;
    pressed_hidden[8] = 0x02;
    check(!chast::parse_show_cursor(pressed_hidden, got, &error),
          "a pressed hint for a hidden cursor is rejected");
    std::vector<uint8_t> unknown_flags = payload;
    unknown_flags[8] = 0x04;
    check(!chast::parse_show_cursor(unknown_flags, got, &error),
          "ShowCursor with unknown flags is rejected");
    std::vector<uint8_t> reserved = payload;
    reserved[9] = 0x01;
    check(!chast::parse_show_cursor(reserved, got, &error),
          "ShowCursor with non-zero reserved bytes is rejected");
}

void test_annotation() {
    chast::AnnotationMessage sent;
    sent.action = chast::AnnotationAction::Begin;
    sent.stroke_id = 7;
    sent.points = {{-1920, 120}, {40, 50}};
    chast::AnnotationMessage got;
    std::string error;
    const std::vector<uint8_t> message = chast::make_annotation(sent);
    check(!message.empty() &&
              message[6] == static_cast<uint8_t>(chast::ControlType::Annotation),
          "Annotation uses its own control type");
    check(chast::parse_annotation(payload_of(message), got, &error) &&
              got.action == chast::AnnotationAction::Begin && got.stroke_id == 7 &&
              got.points.size() == 2 && got.points[0].x == -1920 &&
              got.points[1].y == 50,
          "Annotation round-trips a batched begin stroke");

    sent = chast::AnnotationMessage{};
    sent.action = chast::AnnotationAction::Clear;
    check(chast::parse_annotation(payload_of(chast::make_annotation(sent)), got, &error) &&
              got.action == chast::AnnotationAction::Clear && got.stroke_id == 0 &&
              got.points.empty(),
          "Annotation round-trips clear");

    sent.action = chast::AnnotationAction::Undo;
    sent.stroke_id = 7;
    check(chast::parse_annotation(payload_of(chast::make_annotation(sent)), got, &error) &&
              got.action == chast::AnnotationAction::Undo && got.stroke_id == 7 &&
              got.points.empty(),
          "Annotation round-trips a targeted undo");
    sent.stroke_id = 0;
    check(chast::make_annotation(sent).empty(), "Annotation undo requires a stroke id");

    const std::vector<uint8_t> payload = payload_of(message);
    check(!chast::parse_annotation(
              std::vector<uint8_t>(payload.begin(), payload.end() - 3), got, &error),
          "a truncated Annotation point is rejected");
    std::vector<uint8_t> trailing = payload;
    trailing.push_back(0);
    check(!chast::parse_annotation(trailing, got, &error),
          "Annotation with trailing bytes is rejected");
    std::vector<uint8_t> unknown_action = payload;
    unknown_action[0] = 5;
    check(!chast::parse_annotation(unknown_action, got, &error),
          "Annotation with an unknown action is rejected");
    std::vector<uint8_t> reserved = payload;
    reserved[1] = 1;
    check(!chast::parse_annotation(reserved, got, &error),
          "Annotation with a non-zero reserved byte is rejected");
    std::vector<uint8_t> count_reserved = payload;
    count_reserved[10] = 1;
    check(!chast::parse_annotation(count_reserved, got, &error),
          "Annotation with a non-zero reserved byte after the point count is rejected");
    std::vector<uint8_t> zero_stroke = payload;
    zero_stroke[4] = 0;
    zero_stroke[5] = 0;
    zero_stroke[6] = 0;
    zero_stroke[7] = 0;
    check(!chast::parse_annotation(zero_stroke, got, &error),
          "a drawing Annotation requires a stroke id");

    sent.action = chast::AnnotationAction::Move;
    sent.stroke_id = 9;
    sent.points.assign(chast::kMaxAnnotationPoints + 1, chast::AnnotationPoint{});
    check(chast::make_annotation(sent).empty(),
          "Annotation refuses more than the point bound");
    sent.points = {{chast::kMaxAnnotationCoordinate + 1, 0}};
    check(chast::make_annotation(sent).empty(),
          "Annotation refuses an out-of-range coordinate");
    sent.points.clear();
    check(chast::make_annotation(sent).empty(),
          "Annotation refuses a drawing action with no points");

    sent.action = chast::AnnotationAction::Clear;
    sent.stroke_id = 0;
    sent.points.clear();
    std::vector<uint8_t> clear_with_points = payload_of(chast::make_annotation(sent));
    clear_with_points[8] = 1;  // point count
    clear_with_points[9] = 0;
    for (int i = 0; i < 8; ++i) {
        clear_with_points.push_back(0);
    }
    check(!chast::parse_annotation(clear_with_points, got, &error),
          "clear cannot carry a point");
    clear_with_points.resize(clear_with_points.size() - 8);
    check(!chast::parse_annotation(clear_with_points, got, &error),
          "clear cannot declare a point count");
}

void test_hello_ack() {
    chast::ServerInfo sent;
    sent.codec = chast::VideoCodec::Hevc;
    sent.width = 2560;
    sent.height = 1440;
    sent.source_width = 2560;
    sent.source_height = 1440;
    sent.framerate = 60;
    sent.bitrate = 12000000;
    sent.origin_x = -1920;
    sent.origin_y = -120;
    sent.input_enabled = true;
    sent.clipboard_enabled = true;
    sent.file_transfer_enabled = true;
    sent.microphone_enabled = true;
    sent.privacy_mode_enabled = true;
    sent.port_forward_enabled = true;
    sent.terminal_enabled = true;
    sent.terminal_persist = true;
    sent.record_enabled = true;
    sent.camera_enabled = true;
    sent.session_select_enabled = true;
    sent.remote_config_enabled = true;
    sent.encoder = "mfxhw64 (VDENC HEVC)";
    chast::DisplayDescription primary;
    primary.name = "\\\\.\\DISPLAY1";
    primary.right = 2560;
    primary.bottom = 1440;
    primary.primary = true;
    chast::DisplayDescription portrait;
    portrait.name = "\\\\.\\DISPLAY2";
    portrait.left = -1080;
    portrait.bottom = 1920;
    portrait.rotation_degrees = 90;
    sent.displays = {primary, portrait};
    sent.audio.enabled = true;
    sent.audio.codec = chast::AudioCodec::AAC;
    sent.audio.sample_rate = 48000;
    sent.audio.channels = 2;
    sent.audio.bitrate = 160000;
    sent.audio.frame_samples = chast::kAudioFrameSamples;
    // AudioSpecificConfig for AAC-LC 48 kHz stereo.
    sent.audio.extradata = {0x11, 0x90};

    chast::ServerInfo got;
    std::string error;
    sent.display_topology_revision = 0x8877665544332211ULL;
    const bool parsed = chast::parse_hello_ack(payload_of(chast::make_hello_ack(sent)), got, &error);
    check(parsed, "HelloAck round-trips");
    if (!parsed) {
        std::printf("     %s\n", error.c_str());
        return;
    }
    check(got.display_topology_revision == sent.display_topology_revision, "HelloAck preserves topology revision");
    check(got.codec == sent.codec, "HelloAck keeps the codec");
    check(got.width == sent.width && got.height == sent.height, "HelloAck keeps the size");
    check(got.source_width == 2560 && got.source_height == 1440,
          "HelloAck keeps the captured source size");
    check(got.framerate == sent.framerate && got.bitrate == sent.bitrate,
          "HelloAck keeps the rate control");
    check(got.origin_x == sent.origin_x && got.origin_y == sent.origin_y,
          "HelloAck keeps negative virtual-desktop origins");
    check(got.input_enabled, "HelloAck keeps the input flag");
    check(got.clipboard_enabled, "HelloAck keeps the clipboard flag");
    for (auto direction : {chast::ClipboardDirection::Disabled, chast::ClipboardDirection::HostToViewer,
                           chast::ClipboardDirection::ViewerToHost, chast::ClipboardDirection::Both}) {
        auto directional = sent;
        directional.clipboard_direction = direction;
        chast::ServerInfo decoded;
        check(chast::parse_hello_ack(payload_of(chast::make_hello_ack(directional)), decoded, &error) &&
                  decoded.clipboard_direction == direction, "HelloAck preserves clipboard direction independently of grants");
    }
    check(got.file_transfer_enabled, "HelloAck keeps the file transfer flag");
    check(got.microphone_enabled, "HelloAck keeps the microphone flag");
    check(got.privacy_mode_enabled, "HelloAck keeps the privacy mode flag");
    check(got.port_forward_enabled, "HelloAck keeps the port forward flag");
    check(got.terminal_enabled, "HelloAck keeps the terminal flag");
    check(got.terminal_persist, "HelloAck keeps the terminal persistence flag");
    check(got.record_enabled, "HelloAck keeps the record flag");
    check(got.camera_enabled, "HelloAck keeps the camera flag");
    check(got.session_select_enabled, "HelloAck keeps the session select flag");
    check(got.remote_config_enabled, "HelloAck keeps the remote configuration flag");
    check(got.input_enabled && got.clipboard_enabled && got.audio.enabled &&
              got.file_transfer_enabled && got.microphone_enabled &&
              got.privacy_mode_enabled && got.port_forward_enabled &&
              got.terminal_enabled && got.record_enabled && got.camera_enabled &&
              got.session_select_enabled,
          "HelloAck mask grants every permission");
    check(got.encoder == sent.encoder, "HelloAck keeps the encoder name");
    check(got.displays.size() == 2, "HelloAck keeps the display count");
    if (got.displays.size() == 2) {
        check(got.displays[0].name == primary.name && got.displays[0].primary &&
                  got.displays[0].right == 2560 && got.displays[0].rotation_degrees == 0,
              "HelloAck keeps the primary display");
        check(got.displays[1].left == -1080 && got.displays[1].top == 0 &&
                  got.displays[1].rotation_degrees == 90 && !got.displays[1].primary,
              "HelloAck keeps a rotated display with a negative origin");
    }
    check(got.audio.enabled && got.audio.codec == chast::AudioCodec::AAC &&
              got.audio.sample_rate == sent.audio.sample_rate &&
              got.audio.channels == sent.audio.channels &&
              got.audio.bitrate == sent.audio.bitrate &&
              got.audio.frame_samples == sent.audio.frame_samples &&
              got.audio.extradata == sent.audio.extradata,
          "HelloAck keeps the audio description and decoder config");

    chast::ServerInfo datagram = sent;
    datagram.audio_datagram = true;
    chast::ServerInfo datagram_got;
    check(chast::parse_hello_ack(payload_of(chast::make_hello_ack(datagram)), datagram_got,
                                 &error) &&
              datagram_got.audio_datagram && datagram_got.audio.enabled,
          "HelloAck round-trips the v35 datagram-audio flag");
    datagram.audio_datagram = false;
    check(chast::parse_hello_ack(payload_of(chast::make_hello_ack(datagram)), datagram_got,
                                 &error) &&
              !datagram_got.audio_datagram,
          "HelloAck leaves datagram audio off when it is not announced");

    std::vector<uint8_t> nonzero_reserved = payload_of(chast::make_hello_ack(sent));
    nonzero_reserved[1] = 4;  // v57 clipboard direction follows the codec
    check(!chast::parse_hello_ack(nonzero_reserved, got, &error),
          "HelloAck with an unknown clipboard direction is rejected");
    std::vector<uint8_t> trailing_ack = payload_of(chast::make_hello_ack(sent));
    trailing_ack.push_back(0);
    check(!chast::parse_hello_ack(trailing_ack, got, &error),
          "HelloAck with trailing bytes is rejected");

    chast::ServerInfo opus = sent;
    opus.audio.codec = chast::AudioCodec::Opus;
    opus.audio.frame_samples = chast::kOpusFrameSamples;
    opus.audio.bitrate = 128000;
    opus.audio.extradata.assign(19, 0);
    std::memcpy(opus.audio.extradata.data(), "OpusHead", 8);
    opus.audio.extradata[8] = 1;
    opus.audio.extradata[9] = 2;
    opus.audio.extradata[10] = 0x38;
    opus.audio.extradata[11] = 0x01;  // pre-skip 312, for a 6.5 ms lead
    opus.audio.extradata[14] = 0x80;  // input rate 48000
    opus.audio.extradata[15] = 0xBB;
    chast::ServerInfo opus_got;
    check(chast::parse_hello_ack(payload_of(chast::make_hello_ack(opus)), opus_got, &error) &&
              opus_got.audio.codec == chast::AudioCodec::Opus &&
              opus_got.audio.frame_samples == chast::kOpusFrameSamples &&
              opus_got.audio.extradata == opus.audio.extradata &&
              opus_got.microphone_enabled,
          "HelloAck round-trips an Opus description with the microphone permission");

    auto ack_payload = [&] { return payload_of(chast::make_hello_ack(sent)); };
    const size_t display_count_at = 24 + sent.encoder.size();
    const size_t first_display_at = display_count_at + 2;
    size_t display_bytes = 0;
    for (const chast::DisplayDescription& display : sent.displays) {
        display_bytes += 22 + display.name.size();
    }
    const size_t audio_at = first_display_at + display_bytes;
    auto rejects_ack = [&](std::vector<uint8_t> payload, const char* what) {
        chast::ServerInfo dropped;
        check(!chast::parse_hello_ack(payload, dropped, &error), what);
    };
    std::vector<uint8_t> too_many = ack_payload();
    too_many[display_count_at] = 65;
    too_many[display_count_at + 1] = 0;
    rejects_ack(too_many, "a HelloAck with too many displays is rejected");
    std::vector<uint8_t> bad_rotation = ack_payload();
    bad_rotation[first_display_at + 2 + primary.name.size() + 16] = 45;
    rejects_ack(bad_rotation, "a display with an unknown rotation is rejected");
    std::vector<uint8_t> empty_rect = ack_payload();
    const size_t right_at = first_display_at + 2 + primary.name.size() + 8;
    empty_rect[right_at] = 0;
    empty_rect[right_at + 1] = 0;
    empty_rect[right_at + 2] = 0;
    empty_rect[right_at + 3] = 0;
    rejects_ack(empty_rect, "a display with an empty rect is rejected");
    std::vector<uint8_t> unknown_flags = ack_payload();
    // codec, reserved, size, rate, bitrate, origin, then the flags word.
    constexpr size_t kFlagsAt = 20;
    unknown_flags[kFlagsAt] = 0x00;
    unknown_flags[kFlagsAt + 1] = 0x04;
    rejects_ack(std::move(unknown_flags), "a HelloAck with unknown flags is rejected");

    std::vector<uint8_t> no_audio = ack_payload();
    no_audio.resize(audio_at);
    rejects_ack(std::move(no_audio), "a HelloAck without the audio description is rejected");
    std::vector<uint8_t> audio_flag_only = ack_payload();
    audio_flag_only[kFlagsAt] = 0x03;  // input and clipboard, no audio
    rejects_ack(std::move(audio_flag_only),
                "a HelloAck whose audio flag disagrees with its block is rejected");
    std::vector<uint8_t> audio_block_only = ack_payload();
    audio_block_only[audio_at] = 0;
    rejects_ack(std::move(audio_block_only),
                "a HelloAck that announces audio without the flag is rejected");
    std::vector<uint8_t> datagram_without_audio = ack_payload();
    datagram_without_audio[kFlagsAt] = 0x00;
    datagram_without_audio[kFlagsAt + 1] = 0x10;  // the v35 datagram-audio flag alone
    rejects_ack(std::move(datagram_without_audio),
                "a HelloAck that announces datagram audio without audio is rejected");
    std::vector<uint8_t> unknown_audio_codec = ack_payload();
    unknown_audio_codec[audio_at + 1] = 3;
    rejects_ack(std::move(unknown_audio_codec),
                "a HelloAck with an unknown audio codec is rejected");
    std::vector<uint8_t> no_extradata = ack_payload();
    no_extradata[audio_at + 14] = 0;
    no_extradata[audio_at + 15] = 0;
    rejects_ack(std::move(no_extradata),
                "a HelloAck that announces audio without its config is rejected");
    std::vector<uint8_t> long_extradata = ack_payload();
    long_extradata[audio_at + 14] = static_cast<uint8_t>(chast::kMaxAudioExtradata + 1);
    long_extradata[audio_at + 15] = 0;
    rejects_ack(std::move(long_extradata),
                "a HelloAck with an oversized audio config is rejected");
    std::vector<uint8_t> bad_audio_frame = ack_payload();
    bad_audio_frame[audio_at + 4] = 0;
    bad_audio_frame[audio_at + 5] = 0;
    rejects_ack(std::move(bad_audio_frame),
                "a HelloAck with an unsupported audio frame length is rejected");
    std::vector<uint8_t> bad_audio_rate = ack_payload();
    bad_audio_rate[audio_at + 6] = 0;
    bad_audio_rate[audio_at + 7] = 0;
    bad_audio_rate[audio_at + 8] = 0;
    bad_audio_rate[audio_at + 9] = 0;
    rejects_ack(std::move(bad_audio_rate), "a HelloAck with a bad audio rate is rejected");

    std::vector<uint8_t> no_source = ack_payload();
    no_source.resize(no_source.size() - 17);
    rejects_ack(std::move(no_source), "a HelloAck without the source size is rejected");
    std::vector<uint8_t> empty_source = ack_payload();
    empty_source[empty_source.size() - 17] = 0;
    empty_source[empty_source.size() - 16] = 0;
    empty_source[empty_source.size() - 15] = 0;
    empty_source[empty_source.size() - 14] = 0;
    rejects_ack(std::move(empty_source), "a HelloAck with an empty source picture is rejected");

    std::vector<uint8_t> mask_mismatch = ack_payload();
    mask_mismatch[mask_mismatch.size() - 13] = 0x03;  // flags still say audio too
    mask_mismatch[mask_mismatch.size() - 12] = 0;
    mask_mismatch[mask_mismatch.size() - 11] = 0;
    mask_mismatch[mask_mismatch.size() - 10] = 0;
    rejects_ack(std::move(mask_mismatch),
                "a HelloAck whose permission mask disagrees with its flags is rejected");
    std::vector<uint8_t> unknown_permissions = ack_payload();
    // The mask is the last four bytes before the mode byte; bit 15 is the
    // highest permission the protocol defines, so bit 16 is unknown.
    unknown_permissions[unknown_permissions.size() - 13] = 0x00;
    unknown_permissions[unknown_permissions.size() - 12] = 0x00;
    unknown_permissions[unknown_permissions.size() - 11] = 0x01;
    unknown_permissions[unknown_permissions.size() - 10] = 0x00;
    rejects_ack(std::move(unknown_permissions),
                "a HelloAck granting unknown permissions is rejected");

    sent.input_enabled = false;
    sent.clipboard_enabled = false;
    sent.file_transfer_enabled = false;
    sent.microphone_enabled = false;
    sent.privacy_mode_enabled = false;
    sent.port_forward_enabled = false;
    sent.terminal_enabled = false;
    sent.record_enabled = false;
    sent.audio.enabled = false;
    sent.audio.extradata.clear();
    chast::ServerInfo disabled;
    check(chast::parse_hello_ack(payload_of(chast::make_hello_ack(sent)), disabled, &error) &&
              !disabled.input_enabled && !disabled.clipboard_enabled &&
              !disabled.file_transfer_enabled && !disabled.audio.enabled &&
              !disabled.microphone_enabled && !disabled.privacy_mode_enabled &&
              !disabled.port_forward_enabled && !disabled.terminal_enabled &&
              !disabled.record_enabled,
          "HelloAck reports every permission disabled");
}

void test_files_only_hello_ack() {
    chast::ServerInfo sent;
    sent.files_only = true;
    sent.mode = chast::SessionMode::FileTransfer;
    sent.file_transfer_enabled = true;
    sent.encoder = "none";
    chast::ServerInfo got;
    std::string error;
    const bool parsed =
        chast::parse_hello_ack(payload_of(chast::make_hello_ack(sent)), got, &error);
    check(parsed, "a files-only HelloAck round-trips");
    if (!parsed) {
        std::printf("     %s\n", error.c_str());
        return;
    }
    check(got.files_only, "HelloAck keeps the files-only flag");
    check(got.file_transfer_enabled, "a files-only HelloAck grants file transfer");
    check(got.width == 0 && got.height == 0 && got.source_width == 0 &&
              got.source_height == 0,
          "a files-only HelloAck carries no picture size");
    check(!got.audio.enabled && !got.merged && got.displays.empty(),
          "a files-only HelloAck carries no media");

    auto rejects_ack = [&](const chast::ServerInfo& info, const char* what) {
        chast::ServerInfo dropped;
        check(!chast::parse_hello_ack(payload_of(chast::make_hello_ack(info)), dropped,
                                      &error),
              what);
    };
    chast::ServerInfo picture = sent;
    picture.width = 1280;
    picture.height = 720;
    rejects_ack(picture, "a files-only HelloAck with a picture is rejected");
    chast::ServerInfo source = sent;
    source.source_width = 1280;
    source.source_height = 720;
    rejects_ack(source, "a files-only HelloAck with a source picture is rejected");
    chast::ServerInfo extra = sent;
    extra.input_enabled = true;
    rejects_ack(extra, "a files-only HelloAck that grants input is rejected");
    chast::ServerInfo audio = sent;
    audio.audio.enabled = true;
    audio.audio.extradata = {0x11, 0x90};
    rejects_ack(audio, "a files-only HelloAck that announces audio is rejected");
    rejects_ack(chast::ServerInfo{}, "a HelloAck without a picture and without the flag is rejected");
}

void test_control_only_hello_ack() {
    auto control_info = [](chast::SessionMode mode) {
        chast::ServerInfo info;
        info.control_only = true;
        info.mode = mode;
        info.encoder = "none";
        if (mode == chast::SessionMode::Terminal) {
            info.terminal_enabled = true;
        } else if (mode == chast::SessionMode::Camera) {
            info.camera_enabled = true;
        } else {
            info.port_forward_enabled = true;
        }
        return info;
    };

    for (chast::SessionMode mode : {chast::SessionMode::Terminal, chast::SessionMode::Camera,
                                    chast::SessionMode::PortForward}) {
        chast::ServerInfo got;
        std::string error;
        const bool parsed =
            chast::parse_hello_ack(payload_of(chast::make_hello_ack(control_info(mode))), got,
                                   &error);
        check(parsed, "a control-only HelloAck round-trips");
        if (!parsed) {
            std::printf("     %s\n", error.c_str());
            continue;
        }
        check(got.control_only, "HelloAck keeps the control-only flag");
        check(got.mode == mode, "HelloAck keeps the v41 control session mode");
        check(!got.files_only && !got.merged,
              "a control-only HelloAck is neither files-only nor merged");
        check(got.width == 0 && got.height == 0 && got.source_width == 0 &&
                  got.source_height == 0,
              "a control-only HelloAck carries no picture size");
        check(!got.audio.enabled && got.displays.empty(),
              "a control-only HelloAck carries no media");
        check(mode == chast::SessionMode::Terminal
                  ? got.terminal_enabled
                  : mode == chast::SessionMode::Camera ? got.camera_enabled
                                                       : got.port_forward_enabled,
              "a control-only HelloAck grants its own permission only");
    }

    auto rejects_ack = [](const chast::ServerInfo& info, const char* what) {
        chast::ServerInfo dropped;
        std::string error;
        check(!chast::parse_hello_ack(payload_of(chast::make_hello_ack(info)), dropped,
                                      &error),
              what);
    };
    chast::ServerInfo missing_flag = control_info(chast::SessionMode::Terminal);
    missing_flag.control_only = false;
    rejects_ack(missing_flag, "a terminal HelloAck without the control-only flag is rejected");
    chast::ServerInfo wrong_flag = control_info(chast::SessionMode::FileTransfer);
    wrong_flag.files_only = true;
    wrong_flag.file_transfer_enabled = true;
    rejects_ack(wrong_flag, "a file-transfer HelloAck with the control-only flag is rejected");
    chast::ServerInfo extra = control_info(chast::SessionMode::Terminal);
    extra.camera_enabled = true;
    rejects_ack(extra, "a terminal HelloAck that grants another permission is rejected");
    chast::ServerInfo empty = control_info(chast::SessionMode::Terminal);
    empty.terminal_enabled = false;
    rejects_ack(empty, "a terminal HelloAck without its permission is rejected");
    chast::ServerInfo picture = control_info(chast::SessionMode::Camera);
    picture.width = 640;
    picture.height = 480;
    rejects_ack(picture, "a camera HelloAck with a picture is rejected");
    chast::ServerInfo merged = control_info(chast::SessionMode::PortForward);
    merged.merged = true;
    rejects_ack(merged, "a port-forward HelloAck that claims a merged layout is rejected");

    std::vector<uint8_t> payload =
        payload_of(chast::make_hello_ack(control_info(chast::SessionMode::Terminal)));
    payload[payload.size() - 9] = 5; // session mode precedes the v82 revision
    chast::ServerInfo dropped;
    std::string error;
    check(!chast::parse_hello_ack(payload, dropped, &error),
          "a HelloAck with an unknown session mode is rejected");
}

void test_merged_hello_ack() {
    auto merged_info = [] {
        chast::ServerInfo info;
        info.codec = chast::VideoCodec::H264;
        info.merged = true;
        info.width = 3840;
        info.height = 1080;
        info.source_width = 3840;
        info.source_height = 1080;
        info.origin_x = -1920;
        info.origin_y = 0;
        info.framerate = 30;
        info.bitrate = 8000000;
        info.input_enabled = true;
        info.encoder = "mfxhw64";
        chast::DisplayDescription left;
        left.name = "\\\\.\\DISPLAY1";
        left.left = -1920;
        left.right = 0;
        left.bottom = 1080;
        left.primary = true;
        chast::DisplayDescription right;
        right.name = "\\\\.\\DISPLAY2";
        right.right = 1920;
        right.bottom = 1080;
        info.displays = {left, right};
        return info;
    };

    std::string error;
    chast::ServerInfo sent = merged_info();
    chast::ServerInfo got;
    const bool parsed =
        chast::parse_hello_ack(payload_of(chast::make_hello_ack(sent)), got, &error);
    check(parsed, "a merged HelloAck round-trips");
    if (!parsed) {
        std::printf("     %s\n", error.c_str());
        return;
    }
    check(got.merged, "a merged HelloAck keeps the merged flag");
    check(got.origin_x == -1920 && got.origin_y == 0 &&
              got.source_width == 3840 && got.source_height == 1080,
          "a merged HelloAck keeps the union geometry");
    check(got.displays.size() == 2, "a merged HelloAck lists its member displays");
    check(got.input_enabled, "the merged flag does not disturb the permission mask");

    chast::ServerInfo padded = merged_info();
    padded.source_width = 3841;  // odd union padded up for NV12
    padded.width = 3842;
    chast::ServerInfo padded_got;
    check(chast::parse_hello_ack(payload_of(chast::make_hello_ack(padded)), padded_got, &error) &&
              padded_got.source_width == 3841,
          "a merged HelloAck accepts one pixel of even-size padding");

    auto rejects = [&](const chast::ServerInfo& info, const char* what) {
        chast::ServerInfo dropped;
        check(!chast::parse_hello_ack(payload_of(chast::make_hello_ack(info)), dropped, &error),
              what);
    };
    chast::ServerInfo wrong_origin = merged_info();
    wrong_origin.origin_x = -1919;
    rejects(wrong_origin, "a merged HelloAck whose origin misses the union is rejected");
    chast::ServerInfo wrong_size = merged_info();
    wrong_size.source_width = 3842;
    rejects(wrong_size, "a merged HelloAck whose source misses the union is rejected");
    chast::ServerInfo empty = merged_info();
    empty.displays.clear();
    rejects(empty, "a merged HelloAck with no member displays is rejected");
}

void test_permission_update() {
    chast::PermissionMask permissions = chast::kPermissionAll;
    std::string error;
    check((chast::kPermissionAll & chast::kPermissionFileTransfer) != 0 &&
              (chast::kPermissionAll & chast::kPermissionClipboard) != 0,
          "the permission mask includes clipboard and file transfer");
    check(chast::parse_permission_update(
              payload_of(chast::make_permission_update(chast::kPermissionInput)),
              permissions, &error) &&
              permissions == chast::kPermissionInput,
          "PermissionUpdate round-trips a reduced mask");
    check(chast::parse_permission_update(
              payload_of(chast::make_permission_update(chast::kPermissionAll)),
              permissions, &error) &&
              permissions == chast::kPermissionAll,
          "PermissionUpdate round-trips every permission");

    std::vector<uint8_t> unknown = payload_of(chast::make_permission_update(0));
    unknown[0] = 0x40;  // little-endian bit 6: the one slot outside every permission
    unknown[1] = 0x00;
    check(!chast::parse_permission_update(unknown, permissions, &error),
          "PermissionUpdate with unknown bits is rejected");
    std::vector<uint8_t> trailing = payload_of(chast::make_permission_update(0));
    trailing.push_back(0);
    check(!chast::parse_permission_update(trailing, permissions, &error),
          "PermissionUpdate with trailing bytes is rejected");
    check(!chast::parse_permission_update(std::vector<uint8_t>(1), permissions, &error),
          "short PermissionUpdate is rejected");
}

void test_sas() {
    std::string error;
    check(chast::parse_send_sas(payload_of(chast::make_send_sas()), &error),
          "SendSas round-trips an empty request");
    check(payload_of(chast::make_send_sas()).empty(), "SendSas has no payload");
    std::vector<uint8_t> trailing = payload_of(chast::make_send_sas());
    trailing.push_back(0);
    check(!chast::parse_send_sas(trailing, &error),
          "SendSas with trailing bytes is rejected");

    chast::SasCode code = chast::SasCode::Failed;
    std::string reason;
    check(chast::parse_sas_result(
              payload_of(chast::make_sas_result(chast::SasCode::Ok, {})), code, reason,
              &error) &&
              code == chast::SasCode::Ok && reason.empty(),
          "SasResult round-trips a success");
    check(chast::parse_sas_result(
              payload_of(chast::make_sas_result(
                  chast::SasCode::Unsupported,
                  "Ctrl+Alt+Del needs the Windows service")),
              code, reason, &error) &&
              code == chast::SasCode::Unsupported &&
              reason == "Ctrl+Alt+Del needs the Windows service",
          "SasResult round-trips a refusal with its reason");
    std::vector<uint8_t> unknown_code =
        payload_of(chast::make_sas_result(chast::SasCode::Denied, {}));
    unknown_code[0] = 4;
    check(!chast::parse_sas_result(unknown_code, code, reason, &error),
          "SasResult with an unknown code is rejected");
    const std::string long_reason(400, 'x');
    check(chast::parse_sas_result(
              payload_of(chast::make_sas_result(chast::SasCode::Failed, long_reason)),
              code, reason, &error) &&
              reason.size() == chast::kMaxSasReason,
          "SasResult truncates an oversized reason to the protocol limit");
    std::vector<uint8_t> bad_utf8 =
        payload_of(chast::make_sas_result(chast::SasCode::Failed, {}));
    bad_utf8[1] = 1;
    bad_utf8[2] = 0;
    bad_utf8.push_back(0xFF);
    check(!chast::parse_sas_result(bad_utf8, code, reason, &error),
          "SasResult with a malformed reason is rejected");
    check(!chast::parse_sas_result(std::vector<uint8_t>(), code, reason, &error),
          "empty SasResult is rejected");
}

void test_host_actions() {
    std::string error;
    chast::HostControlRequest request;
    check(chast::parse_host_action_request(
              payload_of(chast::make_host_action_request(
                  {chast::HostAction::Restart, false})),
              request, &error) &&
              request.action == chast::HostAction::Restart && !request.block_input,
          "HostActionRequest round-trips a restart");
    check(chast::parse_host_action_request(
              payload_of(chast::make_host_action_request(
                  {chast::HostAction::LockScreen, false})),
              request, &error) &&
              request.action == chast::HostAction::LockScreen,
          "HostActionRequest round-trips a console lock");
    check(chast::parse_host_action_request(
              payload_of(chast::make_host_action_request(
                  {chast::HostAction::BlockInput, true})),
              request, &error) &&
              request.action == chast::HostAction::BlockInput && request.block_input,
          "HostActionRequest round-trips a block-input request");
    check(chast::parse_host_action_request(
              payload_of(chast::make_host_action_request(
                  {chast::HostAction::BlockInput, false})),
              request, &error) &&
              !request.block_input,
          "HostActionRequest round-trips an unblock request");

    check(chast::make_host_action_request({chast::HostAction::Restart, true}).empty(),
          "a restart that carries a stateful value is refused");
    std::vector<uint8_t> unknown_action =
        payload_of(chast::make_host_action_request({chast::HostAction::LockScreen, false}));
    unknown_action[0] = 4;
    check(!chast::parse_host_action_request(unknown_action, request, &error),
          "HostActionRequest with an unknown action is rejected");
    std::vector<uint8_t> nonzero_value =
        payload_of(chast::make_host_action_request({chast::HostAction::LockScreen, false}));
    nonzero_value[1] = 1;
    check(!chast::parse_host_action_request(nonzero_value, request, &error),
          "HostActionRequest gives a stateless action no value");
    std::vector<uint8_t> bad_block_value =
        payload_of(chast::make_host_action_request({chast::HostAction::BlockInput, true}));
    bad_block_value[1] = 2;
    check(!chast::parse_host_action_request(bad_block_value, request, &error),
          "HostActionRequest with an invalid block state is rejected");
    std::vector<uint8_t> trailing =
        payload_of(chast::make_host_action_request({chast::HostAction::Restart, false}));
    trailing.push_back(0);
    check(!chast::parse_host_action_request(trailing, request, &error),
          "HostActionRequest with trailing bytes is rejected");
    check(!chast::parse_host_action_request(std::vector<uint8_t>(1), request, &error),
          "a short HostActionRequest is rejected");

    chast::HostControlResult result;
    check(chast::parse_host_action_result(
              payload_of(chast::make_host_action_result(
                  {chast::HostAction::Restart, false, chast::HostActionCode::Ok, {}})),
              result, &error) &&
              result.action == chast::HostAction::Restart &&
              result.code == chast::HostActionCode::Ok && result.reason.empty(),
          "HostActionResult round-trips a success");
    check(chast::parse_host_action_result(
              payload_of(chast::make_host_action_result(
                  {chast::HostAction::BlockInput, true, chast::HostActionCode::Ok,
                   "local input is blocked"})),
              result, &error) &&
              result.action == chast::HostAction::BlockInput && result.block_input &&
              result.code == chast::HostActionCode::Ok &&
              result.reason == "local input is blocked",
          "HostActionResult round-trips a block state and its reason");
    check(chast::parse_host_action_result(
              payload_of(chast::make_host_action_result(
                  {chast::HostAction::LockScreen, false, chast::HostActionCode::Busy,
                   "another viewer controls this host"})),
              result, &error) &&
              result.code == chast::HostActionCode::Busy &&
              result.reason == "another viewer controls this host",
          "HostActionResult round-trips a busy refusal");

    check(chast::make_host_action_result(
              {chast::HostAction::Restart, true, chast::HostActionCode::Ok, {}})
              .empty(),
          "a stateless action result cannot claim a block state");
    std::vector<uint8_t> unknown_result_action =
        payload_of(chast::make_host_action_result(
            {chast::HostAction::Restart, false, chast::HostActionCode::Ok, {}}));
    unknown_result_action[0] = 9;
    check(!chast::parse_host_action_result(unknown_result_action, result, &error),
          "HostActionResult with an unknown action is rejected");
    std::vector<uint8_t> unknown_code =
        payload_of(chast::make_host_action_result(
            {chast::HostAction::Restart, false, chast::HostActionCode::Ok, {}}));
    unknown_code[2] = 9;
    check(!chast::parse_host_action_result(unknown_code, result, &error),
          "HostActionResult with an unknown code is rejected");
    std::vector<uint8_t> nonzero_state =
        payload_of(chast::make_host_action_result(
            {chast::HostAction::LockScreen, false, chast::HostActionCode::Ok, {}}));
    nonzero_state[1] = 1;
    check(!chast::parse_host_action_result(nonzero_state, result, &error),
          "HostActionResult gives a stateless action no block state");
    const std::string long_reason(400, 'x');
    check(chast::parse_host_action_result(
              payload_of(chast::make_host_action_result(
                  {chast::HostAction::Restart, false, chast::HostActionCode::Failed,
                   long_reason})),
              result, &error) &&
              result.reason.size() == chast::kMaxHostActionReason,
          "HostActionResult truncates an oversized reason to the protocol limit");
    std::vector<uint8_t> bad_utf8 =
        payload_of(chast::make_host_action_result(
            {chast::HostAction::Restart, false, chast::HostActionCode::Failed, {}}));
    bad_utf8[3] = 1;
    bad_utf8[4] = 0;
    bad_utf8.push_back(0xFF);
    check(!chast::parse_host_action_result(bad_utf8, result, &error),
          "HostActionResult with a malformed reason is rejected");
    check(!chast::parse_host_action_result(std::vector<uint8_t>(), result, &error),
          "empty HostActionResult is rejected");
}

void test_os_login() {
    std::string error;
    std::string password;
    const std::string utf8_password = "hunter2 \xE5\xAF\x86\xE7\xA0\x81";
    check(chast::parse_os_login_request(
              payload_of(chast::make_os_login_request(utf8_password)), password, &error) &&
              password == utf8_password,
          "OsLoginRequest round-trips a UTF-8 password");
    check(chast::make_os_login_request({}).empty(), "an empty password is refused");
    check(chast::make_os_login_request("two\nlines").empty(),
          "a password with a line break is refused");
    check(chast::make_os_login_request("tab\there").empty(),
          "a password with a tab is refused");
    check(chast::make_os_login_request(std::string(1, '\x7f')).empty(),
          "a password with a control character is refused");
    check(chast::make_os_login_request(std::string(chast::kMaxOsLoginPasswordBytes + 1, 'x'))
              .empty(),
          "an oversized password is refused");
    check(chast::make_os_login_request("\xFF").empty(),
          "a malformed UTF-8 password is refused");
    check(chast::parse_os_login_request(
              std::vector<uint8_t>(chast::kMaxOsLoginPasswordBytes, 'x'), password,
              &error) &&
              password.size() == chast::kMaxOsLoginPasswordBytes,
          "a password at the byte limit round-trips");

    check(!chast::parse_os_login_request(std::vector<uint8_t>(), password, &error),
          "an empty OsLoginRequest is rejected");
    std::vector<uint8_t> control_password =
        payload_of(chast::make_os_login_request("hunter2"));
    control_password[3] = '\n';
    check(!chast::parse_os_login_request(control_password, password, &error),
          "OsLoginRequest carrying a control character is rejected");
    std::vector<uint8_t> oversized(chast::kMaxOsLoginPasswordBytes + 1, 'x');
    check(!chast::parse_os_login_request(oversized, password, &error),
          "an oversized OsLoginRequest is rejected");

    chast::OsLoginCode code = chast::OsLoginCode::Ok;
    std::string reason;
    check(chast::parse_os_login_result(
              payload_of(chast::make_os_login_result(chast::OsLoginCode::Ok, {})),
              code, reason, &error) &&
              code == chast::OsLoginCode::Ok && reason.empty(),
          "OsLoginResult round-trips a success");
    check(chast::parse_os_login_result(
              payload_of(chast::make_os_login_result(
                  chast::OsLoginCode::Unsupported,
                  "the host is not at a logon or lock screen")),
              code, reason, &error) &&
              code == chast::OsLoginCode::Unsupported &&
              reason == "the host is not at a logon or lock screen",
          "OsLoginResult round-trips a refusal with its reason");
    std::vector<uint8_t> unknown_code =
        payload_of(chast::make_os_login_result(chast::OsLoginCode::Denied, {}));
    unknown_code[0] = 9;
    check(!chast::parse_os_login_result(unknown_code, code, reason, &error),
          "OsLoginResult with an unknown code is rejected");
    const std::string long_reason(400, 'x');
    check(chast::parse_os_login_result(
              payload_of(chast::make_os_login_result(chast::OsLoginCode::Failed,
                                                     long_reason)),
              code, reason, &error) &&
              reason.size() == chast::kMaxOsLoginReason,
          "OsLoginResult truncates an oversized reason to the protocol limit");
    std::vector<uint8_t> bad_utf8 =
        payload_of(chast::make_os_login_result(chast::OsLoginCode::Failed, {}));
    bad_utf8[1] = 1;
    bad_utf8[2] = 0;
    bad_utf8.push_back(0xFF);
    check(!chast::parse_os_login_result(bad_utf8, code, reason, &error),
          "OsLoginResult with a malformed reason is rejected");
    check(!chast::parse_os_login_result(std::vector<uint8_t>(), code, reason, &error),
          "empty OsLoginResult is rejected");
}

void test_session_select() {
    std::string error;
    check(chast::parse_session_list_request(
              payload_of(chast::make_session_list_request()), &error),
          "SessionListRequest round-trips");
    check(!chast::parse_session_list_request(std::vector<uint8_t>{0}, &error),
          "SessionListRequest with a payload is rejected");

    chast::SessionListResult sent;
    chast::RemoteSession console;
    console.id = 1;
    console.user = "admin";
    console.active = true;
    console.current = true;
    chast::RemoteSession desktop;
    desktop.id = 2;
    desktop.user = "other \xE7\x94\xA8\xE6\x88\xB7";
    desktop.active = true;
    sent.sessions = {console, desktop};
    chast::SessionListResult got;
    check(chast::parse_session_list_result(
              payload_of(chast::make_session_list_result(sent)), got, &error) &&
              got.code == chast::SessionListCode::Ok && got.sessions.size() == 2,
          "SessionListResult round-trips an Ok list");
    if (got.sessions.size() == 2) {
        check(got.sessions[0].id == 1 && got.sessions[0].user == "admin" &&
                  got.sessions[0].active && got.sessions[0].current,
              "SessionListResult keeps the current session flags");
        check(got.sessions[1].id == 2 && got.sessions[1].user == desktop.user &&
                  got.sessions[1].active && !got.sessions[1].current,
              "SessionListResult keeps a UTF-8 user name and clears current");
    }
    chast::SessionListResult refused;
    refused.code = chast::SessionListCode::Denied;
    refused.reason = "session select is disabled";
    check(chast::parse_session_list_result(
              payload_of(chast::make_session_list_result(refused)), got, &error) &&
              got.code == chast::SessionListCode::Denied &&
              got.reason == refused.reason && got.sessions.empty(),
          "SessionListResult round-trips a refusal with its reason");

    chast::SessionListResult empty_answer;
    empty_answer.code = chast::SessionListCode::Unsupported;
    check(chast::parse_session_list_result(
              payload_of(chast::make_session_list_result(empty_answer)), got, &error) &&
              got.code == chast::SessionListCode::Unsupported && got.sessions.empty(),
          "SessionListResult round-trips an Unsupported answer");

    chast::SessionListResult bad = sent;
    bad.sessions[0].id = 0;
    check(chast::make_session_list_result(bad).empty(),
          "SessionListResult with session id 0 is refused");
    bad = sent;
    bad.sessions[0].id = 0xFFFFFFFFu;
    check(chast::make_session_list_result(bad).empty(),
          "SessionListResult with session id 0xFFFFFFFF is refused");
    bad = sent;
    bad.sessions[1].id = bad.sessions[0].id;
    check(chast::make_session_list_result(bad).empty(),
          "SessionListResult with a repeated session id is refused");
    bad = sent;
    bad.sessions[0].user.assign(chast::kMaxSessionUserBytes + 1, 'x');
    check(chast::make_session_list_result(bad).empty(),
          "SessionListResult with an oversized user name is refused");
    bad = sent;
    bad.sessions[0].user = "\xFF";
    check(chast::make_session_list_result(bad).empty(),
          "SessionListResult with a malformed user name is refused");
    bad = sent;
    bad.sessions.resize(chast::kMaxRemoteSessions + 1);
    for (size_t i = 0; i < bad.sessions.size(); ++i) {
        bad.sessions[i].id = static_cast<uint32_t>(i + 1);
    }
    check(chast::make_session_list_result(bad).empty(),
          "SessionListResult with too many sessions is refused");
    bad = refused;
    bad.sessions = {console};
    check(chast::make_session_list_result(bad).empty(),
          "a non-Ok SessionListResult with entries is refused");
    bad = sent;
    bad.code = static_cast<chast::SessionListCode>(9);
    check(chast::make_session_list_result(bad).empty(),
          "SessionListResult with an unknown code is refused");

    std::vector<uint8_t> list_unknown =
        payload_of(chast::make_session_list_result(sent));
    list_unknown[0] = 9;
    check(!chast::parse_session_list_result(list_unknown, got, &error),
          "SessionListResult with an unknown code is rejected");
    std::vector<uint8_t> list_with_entries =
        payload_of(chast::make_session_list_result(sent));
    list_with_entries[0] = static_cast<uint8_t>(chast::SessionListCode::Denied);
    check(!chast::parse_session_list_result(list_with_entries, got, &error),
          "a non-Ok SessionListResult carrying entries is rejected");
    std::vector<uint8_t> list_bad_id =
        payload_of(chast::make_session_list_result(sent));
    // code(1) reason size(2) reason(0) count(2), then the first id.
    list_bad_id[5] = list_bad_id[6] = list_bad_id[7] = list_bad_id[8] = 0;
    check(!chast::parse_session_list_result(list_bad_id, got, &error),
          "SessionListResult with session id 0 is rejected");
    std::vector<uint8_t> list_bad_flags =
        payload_of(chast::make_session_list_result(sent));
    // first entry id(4) then flags at offset 5+4 = 9
    list_bad_flags[9] = 4;
    check(!chast::parse_session_list_result(list_bad_flags, got, &error),
          "SessionListResult with unknown flags is rejected");
    std::vector<uint8_t> list_bad_user =
        payload_of(chast::make_session_list_result(sent));
    // reuse the first entry, give it a one-byte malformed user name
    list_bad_user[10] = 1;
    list_bad_user[11] = 0;
    list_bad_user[12] = 0xFF;
    check(!chast::parse_session_list_result(list_bad_user, got, &error),
          "SessionListResult with a malformed user name is rejected");
    chast::SessionListResult long_user;
    long_user.sessions = {console};
    long_user.sessions[0].user.assign(chast::kMaxSessionUserBytes, 'x');
    std::vector<uint8_t> list_long_user =
        payload_of(chast::make_session_list_result(long_user));
    // first entry user size field at offset 10, grow it past the limit and add
    // the extra byte at the end (the entry is last in this list)
    list_long_user[10] = static_cast<uint8_t>((chast::kMaxSessionUserBytes + 1) & 0xFFu);
    list_long_user[11] = 0;
    list_long_user.push_back('x');
    check(!chast::parse_session_list_result(list_long_user, got, &error),
          "SessionListResult with an oversized user name is rejected");
    std::vector<uint8_t> list_trailing =
        payload_of(chast::make_session_list_result(sent));
    list_trailing.push_back(0);
    check(!chast::parse_session_list_result(list_trailing, got, &error),
          "SessionListResult with trailing bytes is rejected");
    check(!chast::parse_session_list_result(std::vector<uint8_t>(), got, &error),
          "empty SessionListResult is rejected");

    uint32_t session_id = 0;
    check(chast::parse_session_select_request(
              payload_of(chast::make_session_select_request(7)), session_id, &error) &&
              session_id == 7,
          "SessionSelectRequest round-trips");
    check(chast::make_session_select_request(0).empty(),
          "a SessionSelectRequest for session 0 is refused");
    check(chast::make_session_select_request(0xFFFFFFFFu).empty(),
          "a SessionSelectRequest for session 0xFFFFFFFF is refused");
    check(!chast::parse_session_select_request(std::vector<uint8_t>(), session_id, &error),
          "an empty SessionSelectRequest is rejected");
    check(!chast::parse_session_select_request(std::vector<uint8_t>(3, 0), session_id,
                                               &error),
          "a truncated SessionSelectRequest is rejected");
    std::vector<uint8_t> select_zero = payload_of(chast::make_session_select_request(7));
    select_zero[0] = select_zero[1] = select_zero[2] = select_zero[3] = 0;
    check(!chast::parse_session_select_request(select_zero, session_id, &error),
          "a SessionSelectRequest for session 0 is rejected");
    std::vector<uint8_t> select_trailing =
        payload_of(chast::make_session_select_request(7));
    select_trailing.push_back(0);
    check(!chast::parse_session_select_request(select_trailing, session_id, &error),
          "a SessionSelectRequest with trailing bytes is rejected");

    chast::SessionSelectResult accepted;
    accepted.session_id = 3;
    chast::SessionSelectResult select_got;
    check(chast::parse_session_select_result(
              payload_of(chast::make_session_select_result(accepted)), select_got, &error) &&
              select_got.session_id == 3 && select_got.code == chast::SessionSelectCode::Ok &&
              select_got.reason.empty(),
          "SessionSelectResult round-trips an acceptance");
    chast::SessionSelectResult busy;
    busy.session_id = 4;
    busy.code = chast::SessionSelectCode::Busy;
    busy.reason = "another viewer owns the control";
    check(chast::parse_session_select_result(
              payload_of(chast::make_session_select_result(busy)), select_got, &error) &&
              select_got.session_id == 4 && select_got.code == chast::SessionSelectCode::Busy &&
              select_got.reason == busy.reason,
          "SessionSelectResult round-trips a refusal with its reason");
    const std::string long_reason(400, 'x');
    chast::SessionSelectResult long_select;
    long_select.session_id = 5;
    long_select.code = chast::SessionSelectCode::Failed;
    long_select.reason = long_reason;
    check(chast::parse_session_select_result(
              payload_of(chast::make_session_select_result(long_select)), select_got,
              &error) &&
              select_got.reason.size() == chast::kMaxSessionReason,
          "SessionSelectResult truncates an oversized reason to the protocol limit");
    check(chast::make_session_select_result(chast::SessionSelectResult{}).empty(),
          "SessionSelectResult with session id 0 is refused");
    chast::SessionSelectResult bad_code = accepted;
    bad_code.code = static_cast<chast::SessionSelectCode>(9);
    check(chast::make_session_select_result(bad_code).empty(),
          "SessionSelectResult with an unknown code is refused");

    std::vector<uint8_t> select_unknown =
        payload_of(chast::make_session_select_result(accepted));
    select_unknown[4] = 9;
    check(!chast::parse_session_select_result(select_unknown, select_got, &error),
          "SessionSelectResult with an unknown code is rejected");
    std::vector<uint8_t> select_bad_id =
        payload_of(chast::make_session_select_result(accepted));
    select_bad_id[0] = select_bad_id[1] = select_bad_id[2] = select_bad_id[3] = 0;
    check(!chast::parse_session_select_result(select_bad_id, select_got, &error),
          "SessionSelectResult with session id 0 is rejected");
    std::vector<uint8_t> select_bad_reason =
        payload_of(chast::make_session_select_result(accepted));
    // id(4) code(1) reason size(2)
    select_bad_reason[5] = 1;
    select_bad_reason[6] = 0;
    select_bad_reason.push_back(0xFF);
    check(!chast::parse_session_select_result(select_bad_reason, select_got, &error),
          "SessionSelectResult with a malformed reason is rejected");
    std::vector<uint8_t> select_oversized_reason =
        payload_of(chast::make_session_select_result(accepted));
    const size_t oversized_size = chast::kMaxSessionReason + 1;
    select_oversized_reason[5] = static_cast<uint8_t>(oversized_size & 0xFFu);
    select_oversized_reason[6] = static_cast<uint8_t>(oversized_size >> 8u);
    select_oversized_reason.resize(select_oversized_reason.size() + oversized_size, 'x');
    check(!chast::parse_session_select_result(select_oversized_reason, select_got, &error),
          "SessionSelectResult with an oversized reason is rejected");
    std::vector<uint8_t> select_extra =
        payload_of(chast::make_session_select_result(accepted));
    select_extra.push_back(0);
    check(!chast::parse_session_select_result(select_extra, select_got, &error),
          "SessionSelectResult with trailing bytes is rejected");
    check(!chast::parse_session_select_result(std::vector<uint8_t>(), select_got, &error),
          "empty SessionSelectResult is rejected");
}

void test_stream_options() {
    std::string error;
    chast::StreamOptions options;
    check(chast::parse_set_stream_options(
              payload_of(chast::make_set_stream_options(options)), options, &error) &&
              options.codec == chast::StreamCodecPreference::Auto && options.max_fps == 0 &&
              options.quality == chast::StreamQuality::High && options.quality_percent == 0,
          "SetStreamOptions round-trips the defaults");

    chast::StreamOptions asked;
    asked.codec = chast::StreamCodecPreference::Hevc;
    asked.max_fps = 60;
    asked.quality = chast::StreamQuality::Smooth;
    check(chast::parse_set_stream_options(
              payload_of(chast::make_set_stream_options(asked)), options, &error) &&
              options.codec == chast::StreamCodecPreference::Hevc &&
              options.max_fps == 60 &&
              options.quality == chast::StreamQuality::Smooth && options.quality_percent == 0,
          "SetStreamOptions round-trips explicit preferences");

    asked.quality = chast::StreamQuality::Custom;
    asked.quality_percent = 72;
    check(chast::parse_set_stream_options(
              payload_of(chast::make_set_stream_options(asked)), options, &error) &&
              options.quality == chast::StreamQuality::Custom &&
              options.quality_percent == 72,
          "SetStreamOptions round-trips a custom quality percent");
    asked.quality_percent = chast::kMinCustomQualityPercent;
    check(chast::parse_set_stream_options(
              payload_of(chast::make_set_stream_options(asked)), options, &error) &&
              options.quality_percent == chast::kMinCustomQualityPercent,
          "SetStreamOptions accepts the bottom of the custom quality range");
    asked.quality_percent = chast::kMaxCustomQualityPercent;
    check(chast::parse_set_stream_options(
              payload_of(chast::make_set_stream_options(asked)), options, &error) &&
              options.quality_percent == chast::kMaxCustomQualityPercent,
          "SetStreamOptions accepts the top of the custom quality range");
    asked.quality_percent = chast::kMinCustomQualityPercent - 1;
    check(!chast::parse_set_stream_options(
              payload_of(chast::make_set_stream_options(asked)), options, &error),
          "SetStreamOptions rejects a custom quality below the range");
    asked.quality_percent = chast::kMaxCustomQualityPercent + 1;
    check(!chast::parse_set_stream_options(
              payload_of(chast::make_set_stream_options(asked)), options, &error),
          "SetStreamOptions rejects a custom quality past the range");

    asked.quality = chast::StreamQuality::Smooth;
    asked.quality_percent = 0;
    asked.max_fps = chast::kMaxStreamFps;
    check(chast::parse_set_stream_options(
              payload_of(chast::make_set_stream_options(asked)), options, &error) &&
              options.max_fps == chast::kMaxStreamFps,
          "SetStreamOptions accepts the top of the frame-cap range");
    asked.max_fps = chast::kMaxStreamFps + 1;
    check(!chast::parse_set_stream_options(
              payload_of(chast::make_set_stream_options(asked)), options, &error),
          "SetStreamOptions rejects a frame cap past the range");

    asked.max_fps = 0;
    asked.quality = chast::StreamQuality::Balanced;
    asked.codec = chast::StreamCodecPreference::Av1;
    check(chast::parse_set_stream_options(
              payload_of(chast::make_set_stream_options(asked)), options, &error) &&
              options.codec == chast::StreamCodecPreference::Av1,
          "SetStreamOptions round-trips an AV1 preference");

    std::vector<uint8_t> unknown_codec =
        payload_of(chast::make_set_stream_options(chast::StreamOptions{}));
    unknown_codec[0] = 5;
    check(!chast::parse_set_stream_options(unknown_codec, options, &error),
          "SetStreamOptions with an unknown codec is rejected");
    std::vector<uint8_t> unknown_quality =
        payload_of(chast::make_set_stream_options(chast::StreamOptions{}));
    unknown_quality[3] = 4;
    check(!chast::parse_set_stream_options(unknown_quality, options, &error),
          "SetStreamOptions with an unknown quality is rejected");
    std::vector<uint8_t> preset_percent =
        payload_of(chast::make_set_stream_options(chast::StreamOptions{}));
    preset_percent[5] = 50;
    check(!chast::parse_set_stream_options(preset_percent, options, &error),
          "SetStreamOptions rejects a percent beside a preset quality");
    std::vector<uint8_t> trailing =
        payload_of(chast::make_set_stream_options(chast::StreamOptions{}));
    trailing.push_back(0);
    check(!chast::parse_set_stream_options(trailing, options, &error),
          "SetStreamOptions with trailing bytes is rejected");
    check(!chast::parse_set_stream_options(std::vector<uint8_t>(3), options, &error),
          "short SetStreamOptions is rejected");
    check(!chast::parse_set_stream_options(std::vector<uint8_t>(5), options, &error),
          "a v66 SetStreamOptions without the percent byte is rejected");

    chast::StreamOptionsResult result;
    chast::StreamOptionsResult sent;
    sent.code = chast::StreamOptionsCode::Ok;
    sent.codec = chast::VideoCodec::Hevc;
    sent.fps = 30;
    sent.quality = chast::StreamQuality::Balanced;
    check(chast::parse_stream_options_result(
              payload_of(chast::make_stream_options_result(sent)), result, &error) &&
              result.code == chast::StreamOptionsCode::Ok &&
              result.codec == chast::VideoCodec::Hevc && result.fps == 30 &&
              result.quality == chast::StreamQuality::Balanced && result.reason.empty(),
          "StreamOptionsResult round-trips an acceptance");

    sent.code = chast::StreamOptionsCode::Unsupported;
    sent.reason = "no HEVC encoder is available";
    check(chast::parse_stream_options_result(
              payload_of(chast::make_stream_options_result(sent)), result, &error) &&
              result.code == chast::StreamOptionsCode::Unsupported &&
              result.reason == "no HEVC encoder is available",
          "StreamOptionsResult round-trips a refusal with its reason");

    sent.code = chast::StreamOptionsCode::Ok;
    sent.reason.clear();
    sent.quality = chast::StreamQuality::Custom;
    sent.quality_percent = 65;
    check(chast::parse_stream_options_result(
              payload_of(chast::make_stream_options_result(sent)), result, &error) &&
              result.quality == chast::StreamQuality::Custom &&
              result.quality_percent == 65,
          "StreamOptionsResult round-trips a custom quality percent");
    sent.quality_percent = chast::kMinCustomQualityPercent - 1;
    check(!chast::parse_stream_options_result(
              payload_of(chast::make_stream_options_result(sent)), result, &error),
          "StreamOptionsResult rejects a custom quality below the range");
    sent.quality = chast::StreamQuality::Balanced;
    sent.quality_percent = 0;
    preset_percent = payload_of(chast::make_stream_options_result(sent));
    preset_percent[6] = 50;
    check(!chast::parse_stream_options_result(preset_percent, result, &error),
          "StreamOptionsResult rejects a percent beside a preset quality");

    std::vector<uint8_t> unknown_result =
        payload_of(chast::make_stream_options_result(sent));
    unknown_result[0] = 4;
    check(!chast::parse_stream_options_result(unknown_result, result, &error),
          "StreamOptionsResult with an unknown code is rejected");

    sent.codec = chast::VideoCodec::Av1;
    check(chast::parse_stream_options_result(
              payload_of(chast::make_stream_options_result(sent)), result, &error) &&
              result.codec == chast::VideoCodec::Av1,
          "StreamOptionsResult carries AV1");
    sent.codec = chast::VideoCodec::Vp9; sent.chroma = chast::VideoChroma::Yuv444;
    check(chast::parse_stream_options_result(payload_of(chast::make_stream_options_result(sent)), result, &error) &&
          result.codec == sent.codec && result.chroma == sent.chroma, "StreamOptionsResult carries VP9 I444");
    sent.codec = chast::VideoCodec::Hevc;
    check(!chast::parse_stream_options_result(payload_of(chast::make_stream_options_result(sent)), result, &error),
          "StreamOptionsResult rejects unsupported codec and chroma combinations");
    sent.chroma = chast::VideoChroma::Yuv420;

    std::vector<uint8_t> unknown_result_codec =
        payload_of(chast::make_stream_options_result(sent));
    unknown_result_codec[1] = 5;
    check(!chast::parse_stream_options_result(unknown_result_codec, result, &error),
          "StreamOptionsResult with an unknown codec is rejected");
    std::vector<uint8_t> unknown_result_quality =
        payload_of(chast::make_stream_options_result(sent));
    unknown_result_quality[4] = 3;
    check(!chast::parse_stream_options_result(unknown_result_quality, result, &error),
          "StreamOptionsResult with an unknown quality is rejected");
    std::vector<uint8_t> high_fps =
        payload_of(chast::make_stream_options_result(sent));
    high_fps[2] = static_cast<uint8_t>((chast::kMaxStreamFps + 1) & 0xFF);
    high_fps[3] = static_cast<uint8_t>((chast::kMaxStreamFps + 1) >> 8);
    check(!chast::parse_stream_options_result(high_fps, result, &error),
          "StreamOptionsResult with an out-of-range frame rate is rejected");

    sent.reason = std::string(400, 'x');
    check(chast::parse_stream_options_result(
              payload_of(chast::make_stream_options_result(sent)), result, &error) &&
              result.reason.size() == chast::kMaxStreamOptionReason,
          "StreamOptionsResult truncates an oversized reason to the protocol limit");

    std::vector<uint8_t> bad_utf8 =
        payload_of(chast::make_stream_options_result(chast::StreamOptionsResult{}));
    bad_utf8[5] = 1;
    bad_utf8[6] = 0;
    bad_utf8.push_back(0xFF);
    check(!chast::parse_stream_options_result(bad_utf8, result, &error),
          "StreamOptionsResult with a malformed reason is rejected");
    check(!chast::parse_stream_options_result(std::vector<uint8_t>(), result, &error),
          "empty StreamOptionsResult is rejected");
}

void test_remote_config() {
    std::string error;
    chast::RemoteConfigRequest change;
    change.keys = chast::kRemoteConfigClipboard | chast::kRemoteConfigTerminal;
    change.values = chast::kRemoteConfigClipboard;
    chast::RemoteConfigRequest got_request;
    check(chast::parse_remote_config_request(
              payload_of(chast::make_remote_config_request(change)), got_request, &error) &&
              got_request.keys == change.keys && got_request.values == change.values,
          "RemoteConfigRequest round-trips a change");
    chast::RemoteConfigRequest read;
    check(chast::parse_remote_config_request(
              payload_of(chast::make_remote_config_request(read)), got_request, &error) &&
              got_request.keys == 0 && got_request.values == 0,
          "RemoteConfigRequest round-trips a read");
    check(chast::make_remote_config_request(
              chast::RemoteConfigRequest{static_cast<uint32_t>(chast::kRemoteConfigAll) |
                                             (1u << 14),
                                         0})
              .empty(),
          "RemoteConfigRequest with an unknown key is refused");
    check(chast::make_remote_config_request(
              chast::RemoteConfigRequest{chast::kRemoteConfigAudio,
                                         chast::kRemoteConfigClipboard})
              .empty(),
          "RemoteConfigRequest with a value without its key is refused");
    check(!chast::parse_remote_config_request(std::vector<uint8_t>(), got_request, &error),
          "empty RemoteConfigRequest is rejected");
    check(!chast::parse_remote_config_request(std::vector<uint8_t>(7, 0), got_request,
                                              &error),
          "truncated RemoteConfigRequest is rejected");
    std::vector<uint8_t> request_trailing =
        payload_of(chast::make_remote_config_request(read));
    request_trailing.push_back(0);
    check(!chast::parse_remote_config_request(request_trailing, got_request, &error),
          "RemoteConfigRequest with trailing bytes is rejected");
    std::vector<uint8_t> request_unknown =
        payload_of(chast::make_remote_config_request(read));
    request_unknown[0] = 0;
    request_unknown[1] = 0x40;
    check(!chast::parse_remote_config_request(request_unknown, got_request, &error),
          "RemoteConfigRequest with an unknown key is rejected");

    chast::RemoteConfigState state;
    state.flags = chast::kRemoteConfigClipboard | chast::kRemoteConfigLockAfterSessionEnd;
    chast::RemoteConfigState got_state;
    check(chast::parse_remote_config_state(
              payload_of(chast::make_remote_config_state(state)), got_state, &error) &&
              got_state.code == chast::RemoteConfigCode::Ok &&
              got_state.flags == state.flags && got_state.reason.empty(),
          "RemoteConfigState round-trips the flags snapshot");
    chast::RemoteConfigState denied;
    denied.code = chast::RemoteConfigCode::Denied;
    denied.reason = "the host settings are read-only";
    check(chast::parse_remote_config_state(
              payload_of(chast::make_remote_config_state(denied)), got_state, &error) &&
              got_state.code == chast::RemoteConfigCode::Denied &&
              got_state.reason == denied.reason && got_state.flags == 0,
          "RemoteConfigState round-trips a refusal with its reason");
    chast::RemoteConfigState refused_with_flags;
    refused_with_flags.flags = chast::kRemoteConfigAudio;
    refused_with_flags.code = chast::RemoteConfigCode::Busy;
    check(chast::make_remote_config_state(refused_with_flags).empty(),
          "a non-Ok RemoteConfigState with flags is refused");
    chast::RemoteConfigState long_reason;
    long_reason.code = chast::RemoteConfigCode::Failed;
    long_reason.reason = std::string(400, 'x');
    check(chast::parse_remote_config_state(
              payload_of(chast::make_remote_config_state(long_reason)), got_state,
              &error) &&
              got_state.reason.size() == chast::kMaxRemoteConfigReason,
          "RemoteConfigState truncates an oversized reason to the protocol limit");
    std::vector<uint8_t> state_unknown_code =
        payload_of(chast::make_remote_config_state(denied));
    state_unknown_code[4] = 9;
    check(!chast::parse_remote_config_state(state_unknown_code, got_state, &error),
          "RemoteConfigState with an unknown code is rejected");
    std::vector<uint8_t> state_flags_with_refusal =
        payload_of(chast::make_remote_config_state(denied));
    state_flags_with_refusal[0] = 1;
    check(!chast::parse_remote_config_state(state_flags_with_refusal, got_state, &error),
          "RemoteConfigState carrying flags with a refusal is rejected");
    std::vector<uint8_t> state_bad_reason =
        payload_of(chast::make_remote_config_state(denied));
    state_bad_reason[5] = 1;
    state_bad_reason[6] = 0;
    state_bad_reason.push_back(0xFF);
    check(!chast::parse_remote_config_state(state_bad_reason, got_state, &error),
          "RemoteConfigState with a malformed reason is rejected");
    std::vector<uint8_t> state_trailing =
        payload_of(chast::make_remote_config_state(state));
    state_trailing.push_back(0);
    check(!chast::parse_remote_config_state(state_trailing, got_state, &error),
          "RemoteConfigState with trailing bytes is rejected");
    check(!chast::parse_remote_config_state(std::vector<uint8_t>(), got_state, &error),
          "empty RemoteConfigState is rejected");
}

void test_privacy_mode() {
    std::string error;
    bool enabled = false;
    check(chast::parse_set_privacy_mode(
              payload_of(chast::make_set_privacy_mode(true)), enabled, &error) &&
              enabled,
          "SetPrivacyMode round-trips an enable request");
    check(chast::parse_set_privacy_mode(
              payload_of(chast::make_set_privacy_mode(false)), enabled, &error) &&
              !enabled,
          "SetPrivacyMode round-trips a disable request");
    std::vector<uint8_t> bad_flag = payload_of(chast::make_set_privacy_mode(true));
    bad_flag[0] = 2;
    check(!chast::parse_set_privacy_mode(bad_flag, enabled, &error),
          "SetPrivacyMode with an invalid flag is rejected");
    std::vector<uint8_t> trailing = payload_of(chast::make_set_privacy_mode(true));
    trailing.push_back(0);
    check(!chast::parse_set_privacy_mode(trailing, enabled, &error),
          "SetPrivacyMode with trailing bytes is rejected");
    check(!chast::parse_set_privacy_mode(std::vector<uint8_t>(), enabled, &error),
          "empty SetPrivacyMode is rejected");

    chast::PrivacyModeCode code = chast::PrivacyModeCode::Failed;
    std::string reason;
    check(chast::parse_privacy_mode_state(
              payload_of(chast::make_privacy_mode_state(true, chast::PrivacyModeCode::Ok, {})),
              enabled, code, reason, &error) &&
              enabled && code == chast::PrivacyModeCode::Ok && reason.empty(),
          "PrivacyModeState round-trips an enabled state");
    check(chast::parse_privacy_mode_state(
              payload_of(chast::make_privacy_mode_state(false, chast::PrivacyModeCode::Denied,
                                                         "permission revoked")),
              enabled, code, reason, &error) &&
              !enabled && code == chast::PrivacyModeCode::Denied &&
              reason == "permission revoked",
          "PrivacyModeState round-trips a refusal with its reason");
    std::vector<uint8_t> inconsistent =
        payload_of(chast::make_privacy_mode_state(false, chast::PrivacyModeCode::Failed, {}));
    inconsistent[0] = 1;
    check(!chast::parse_privacy_mode_state(inconsistent, enabled, code, reason, &error),
          "PrivacyModeState that reports a failure as enabled is rejected");
    std::vector<uint8_t> unknown_code =
        payload_of(chast::make_privacy_mode_state(false, chast::PrivacyModeCode::Denied, {}));
    unknown_code[1] = 4;
    check(!chast::parse_privacy_mode_state(unknown_code, enabled, code, reason, &error),
          "PrivacyModeState with an unknown code is rejected");
    const std::string long_reason(400, 'x');
    check(chast::parse_privacy_mode_state(
              payload_of(chast::make_privacy_mode_state(
                  false, chast::PrivacyModeCode::Failed, long_reason)),
              enabled, code, reason, &error) &&
              reason.size() == chast::kMaxPrivacyModeReason,
          "PrivacyModeState truncates an oversized reason to the protocol limit");
    std::vector<uint8_t> bad_utf8 =
        payload_of(chast::make_privacy_mode_state(false, chast::PrivacyModeCode::Failed, {}));
    bad_utf8[2] = 1;
    bad_utf8[3] = 0;
    bad_utf8.push_back(0xFF);
    check(!chast::parse_privacy_mode_state(bad_utf8, enabled, code, reason, &error),
          "PrivacyModeState with a malformed reason is rejected");

    chast::DesktopKind kind = chast::DesktopKind::Unavailable;
    check(chast::parse_desktop_state(payload_of(chast::make_desktop_state(
                                         chast::DesktopKind::Secure)),
                                     kind, &error) &&
              kind == chast::DesktopKind::Secure,
          "DesktopState round-trips a secure desktop");
    std::vector<uint8_t> unknown_kind =
        payload_of(chast::make_desktop_state(chast::DesktopKind::Default));
    unknown_kind[0] = 3;
    check(!chast::parse_desktop_state(unknown_kind, kind, &error),
          "DesktopState with an unknown kind is rejected");
    check(!chast::parse_desktop_state(std::vector<uint8_t>(2), kind, &error),
          "DesktopState with trailing bytes is rejected");
}

void test_display_switch() {
    std::string error;
    uint16_t display = chast::kDisplayAuto;
    uint64_t request_id = 0;
    uint64_t revision = 0;
    check(chast::parse_switch_display(payload_of(chast::make_switch_display(3, 5, 0x8877665544332211ULL)),
          display, &error, &request_id, &revision) && request_id == 5 && revision == 0x8877665544332211ULL,
          "SwitchDisplay carries an independent 64-bit topology revision");
    auto old_switch = payload_of(chast::make_switch_display(3, 5, 9));
    old_switch.resize(old_switch.size() - 8);
    check(!chast::parse_switch_display(old_switch, display, &error), "v81 indexed switch is rejected");
    check(chast::parse_switch_display(payload_of(chast::make_switch_display(3, 0x1122334455667788ULL)),
          display, &error, &request_id) && display == 3 && request_id == 0x1122334455667788ULL,
          "SwitchDisplay round-trips all 64 request-id bits");
    check(!chast::parse_switch_display(std::vector<uint8_t>{3, 0}, display, &error, &request_id),
          "v79 switch without a request id is rejected");
    check(chast::parse_switch_display(payload_of(chast::make_switch_display(3)), display,
                                      &error) &&
              display == 3,
          "SwitchDisplay round-trips an explicit index");
    check(chast::parse_switch_display(
              payload_of(chast::make_switch_display(chast::kDisplayAuto)), display, &error) &&
              display == chast::kDisplayAuto,
          "SwitchDisplay round-trips the host-default index");
    std::vector<uint8_t> short_switch = payload_of(chast::make_switch_display(1));
    short_switch.pop_back();
    check(!chast::parse_switch_display(short_switch, display, &error),
          "short SwitchDisplay is rejected");
    std::vector<uint8_t> trailing_switch = payload_of(chast::make_switch_display(1));
    trailing_switch.push_back(0);
    check(!chast::parse_switch_display(trailing_switch, display, &error),
          "SwitchDisplay with trailing bytes is rejected");

    uint16_t result_index = 0;
    chast::DisplaySwitchCode code = chast::DisplaySwitchCode::Busy;
    std::string reason;
    check(chast::parse_display_switch_result(payload_of(chast::make_display_switch_result(
          2, chast::DisplaySwitchCode::Failed, "failure", 0x8877665544332211ULL)),
          result_index, code, reason, &error, &request_id) && result_index == 2 &&
          request_id == 0x8877665544332211ULL && reason == "failure" && code == chast::DisplaySwitchCode::Failed,
          "switch refusal echoes its full request id");
    check(chast::parse_display_switch_result(
              payload_of(chast::make_display_switch_result(
                  2, chast::DisplaySwitchCode::Ok, std::string())),
              result_index, code, reason, &error) &&
              result_index == 2 && code == chast::DisplaySwitchCode::Ok && reason.empty(),
          "DisplaySwitchResult round-trips Ok without a reason");
    const std::string chinese = "该显示器已被拔出";
    check(chast::parse_display_switch_result(
              payload_of(chast::make_display_switch_result(
                  5, chast::DisplaySwitchCode::NotFound, chinese)),
              result_index, code, reason, &error) &&
              result_index == 5 && code == chast::DisplaySwitchCode::NotFound &&
              reason == chinese,
          "DisplaySwitchResult round-trips a UTF-8 reason");

    // A reason longer than the cap is cut between characters, never inside
    // one, so the result still parses.
    std::string long_reason(250, 'a');
    for (int i = 0; i < 10; ++i) {
        long_reason += chinese;
    }
    check(chast::parse_display_switch_result(
              payload_of(chast::make_display_switch_result(
                  0, chast::DisplaySwitchCode::Failed, long_reason)),
              result_index, code, reason, &error) &&
              reason.size() <= chast::kMaxDisplaySwitchReason && !reason.empty(),
          "an over-long result reason is truncated on a character boundary");

    std::vector<uint8_t> unknown_code = payload_of(chast::make_display_switch_result(
        0, chast::DisplaySwitchCode::Ok, std::string()));
    unknown_code[2] = 9;
    check(!chast::parse_display_switch_result(unknown_code, result_index, code, reason, &error),
          "DisplaySwitchResult with an unknown code is rejected");

    const uint16_t overlong_size =
        static_cast<uint16_t>(chast::kMaxDisplaySwitchReason + 1);
    std::vector<uint8_t> overlong(5, 0);
    overlong[3] = static_cast<uint8_t>(overlong_size & 0xFFu);
    overlong[4] = static_cast<uint8_t>(overlong_size >> 8);
    overlong.resize(5 + overlong_size, 'a');
    overlong.resize(overlong.size() + 8, 0);
    check(!chast::parse_display_switch_result(
              payload_of(chast::make_control(chast::ControlType::DisplaySwitchResult, overlong)),
              result_index, code, reason, &error),
          "DisplaySwitchResult with an over-long reason is rejected");

    std::vector<uint8_t> malformed(14, 0);
    malformed[3] = 1;
    malformed[5] = 0xFF;
    check(!chast::parse_display_switch_result(
              payload_of(chast::make_control(chast::ControlType::DisplaySwitchResult, malformed)),
              result_index, code, reason, &error),
          "DisplaySwitchResult with a malformed reason is rejected");

    std::vector<uint8_t> trailing_result = payload_of(chast::make_display_switch_result(
        0, chast::DisplaySwitchCode::Ok, std::string()));
    trailing_result.push_back(0);
    check(!chast::parse_display_switch_result(trailing_result, result_index, code, reason,
                                              &error),
          "DisplaySwitchResult with trailing bytes is rejected");
}

void test_display_follow() {
    std::string error;
    uint8_t flags = 0xFF;
    uint64_t request_id = 0;
    constexpr uint64_t id = 0x8877665544332211ULL;
    check(chast::parse_set_display_follow(payload_of(chast::make_set_display_follow(1, id)),
          flags, &error, &request_id) && request_id == id && flags == 1, "follow preserves all request id bits");
    chast::DisplayFollowState tagged{0, chast::DisplayFollowCode::Failed, "refused", id}, decoded;
    check(chast::parse_display_follow_state(payload_of(chast::make_display_follow_state(tagged)), decoded, &error) &&
          decoded.request_id == id && decoded.reason == "refused", "follow refusal echoes request id");
    auto old_follow = payload_of(chast::make_display_follow_state(tagged));
    old_follow.resize(old_follow.size() - 8);
    check(!chast::parse_display_follow_state(old_follow, decoded, &error), "v80 follow reply is rejected");
    check(chast::parse_set_display_follow(payload_of(chast::make_set_display_follow(0)),
                                          flags, &error) &&
              flags == 0,
          "SetDisplayFollow round-trips following off");
    check(chast::parse_set_display_follow(
              payload_of(chast::make_set_display_follow(chast::kDisplayFollowAll)), flags,
              &error) &&
              flags == chast::kDisplayFollowAll,
          "SetDisplayFollow round-trips both modes");
    check(chast::make_set_display_follow(0x80).empty(),
          "the SetDisplayFollow maker refuses unknown flags");
    std::vector<uint8_t> unknown_flags =
        payload_of(chast::make_set_display_follow(chast::kDisplayFollowCursor));
    unknown_flags[0] = 0x08;
    check(!chast::parse_set_display_follow(unknown_flags, flags, &error),
          "SetDisplayFollow with unknown flags is rejected");
    auto extra_follow = payload_of(chast::make_set_display_follow(0, id)); extra_follow.push_back(0);
    check(!chast::parse_set_display_follow(extra_follow, flags, &error),
          "SetDisplayFollow with trailing bytes is rejected");

    chast::DisplayFollowState state;
    chast::DisplayFollowState sent;
    sent.flags = chast::kDisplayFollowCursor | chast::kDisplayFollowWindow;
    sent.code = chast::DisplayFollowCode::Ok;
    check(chast::parse_display_follow_state(
              payload_of(chast::make_display_follow_state(sent)), state, &error) &&
              state.flags == sent.flags && state.code == chast::DisplayFollowCode::Ok &&
              state.reason.empty(),
          "DisplayFollowState round-trips the enabled modes");
    const std::string chinese = "输入权限已被撤销";
    sent.flags = 0;
    sent.code = chast::DisplayFollowCode::Failed;
    sent.reason = chinese;
    check(chast::parse_display_follow_state(
              payload_of(chast::make_display_follow_state(sent)), state, &error) &&
              state.flags == 0 && state.code == chast::DisplayFollowCode::Failed &&
              state.reason == chinese,
          "DisplayFollowState round-trips a refusal with a UTF-8 reason");
    sent.flags = chast::kDisplayFollowCursor;
    check(chast::make_display_follow_state(sent).empty(),
          "the DisplayFollowState maker refuses flags on a refusal");

    std::string long_reason(250, 'a');
    for (int i = 0; i < 10; ++i) {
        long_reason += chinese;
    }
    sent.flags = 0;
    sent.reason = long_reason;
    check(chast::parse_display_follow_state(
              payload_of(chast::make_display_follow_state(sent)), state, &error) &&
              state.reason.size() <= chast::kMaxDisplayFollowReason && !state.reason.empty(),
          "an over-long follow reason is truncated on a character boundary");

    std::vector<uint8_t> unknown_code = payload_of(chast::make_display_follow_state(sent));
    unknown_code[1] = 9;
    check(!chast::parse_display_follow_state(unknown_code, state, &error),
          "DisplayFollowState with an unknown code is rejected");
    std::vector<uint8_t> trailing_state = payload_of(chast::make_display_follow_state(sent));
    trailing_state.push_back(0);
    check(!chast::parse_display_follow_state(trailing_state, state, &error),
          "DisplayFollowState with trailing bytes is rejected");

    const uint16_t overlong_size =
        static_cast<uint16_t>(chast::kMaxDisplayFollowReason + 1);
    std::vector<uint8_t> overlong(4, 0);
    overlong[2] = static_cast<uint8_t>(overlong_size & 0xFFu);
    overlong[3] = static_cast<uint8_t>(overlong_size >> 8);
    overlong.resize(4 + overlong_size, 'a');
    overlong.resize(overlong.size() + 8, 0);
    check(!chast::parse_display_follow_state(
              payload_of(chast::make_control(chast::ControlType::DisplayFollowState,
                                             overlong)),
              state, &error),
          "DisplayFollowState with an over-long reason is rejected");
}

void test_display_modes() {
    std::string error;
    uint16_t display = chast::kDisplayAuto;
    constexpr uint64_t id = 0x8877665544332211ULL;
    uint64_t request_id = 0;
    uint64_t revision = 0;
    check(chast::parse_list_display_modes(payload_of(chast::make_list_display_modes(2, 5, id)), display,
          &error, &request_id, &revision) && request_id == 5 && revision == id,
          "mode query preserves independent topology revision");
    check(chast::parse_list_display_modes(payload_of(chast::make_list_display_modes(2, id)), display,
          &error, &request_id) && display == 2 && request_id == id, "list query preserves all request id bits");
    uint16_t w = 0, h = 0, hz = 0;
    check(chast::parse_set_display_mode(payload_of(chast::make_set_display_mode(2, 800, 600, 60, 5, id)),
          display, w, h, hz, &error, &request_id, &revision) && request_id == 5 && revision == id,
          "mode change preserves independent topology revision");
    check(chast::parse_set_display_mode(payload_of(chast::make_set_display_mode(2, 800, 600, 60, id)),
          display, w, h, hz, &error, &request_id) && request_id == id && w == 800 && h == 600 && hz == 60,
          "mode request preserves request id and dimensions");
    chast::DisplayModeCode id_code;
    std::string id_reason;
    auto tagged_mode = payload_of(chast::make_display_mode_result(2, 800, 600, 60, chast::DisplayModeCode::Busy, "busy", id));
    check(chast::parse_display_mode_result(tagged_mode, display, w, h, hz, id_code, id_reason, &error, &request_id) &&
          request_id == id && id_code == chast::DisplayModeCode::Busy && id_reason == "busy", "mode refusal echoes request id");
    tagged_mode.resize(tagged_mode.size() - 8);
    check(!chast::parse_display_mode_result(tagged_mode, display, w, h, hz, id_code, id_reason, &error), "v80 mode reply is rejected");
    check(chast::parse_list_display_modes(payload_of(chast::make_list_display_modes(2)), display,
                                          &error) &&
              display == 2,
          "ListDisplayModes round-trips the display index");
    std::vector<uint8_t> short_list = payload_of(chast::make_list_display_modes(1));
    short_list.pop_back();
    check(!chast::parse_list_display_modes(short_list, display, &error),
          "short ListDisplayModes is rejected");
    std::vector<uint8_t> trailing_list = payload_of(chast::make_list_display_modes(1));
    trailing_list.push_back(0);
    check(!chast::parse_list_display_modes(trailing_list, display, &error),
          "ListDisplayModes with trailing bytes is rejected");

    chast::DisplayModeList sent;
    sent.display = 4;
    sent.request_id = id;
    sent.code = chast::DisplayModeCode::Ok;
    sent.modes = {
        chast::DisplayModeInfo{2560, 1440, 165, false},
        chast::DisplayModeInfo{1920, 1080, 60, true},
        chast::DisplayModeInfo{1280, 720, 60, false},
    };
    chast::DisplayModeList got;
    check(chast::parse_display_modes(payload_of(chast::make_display_modes(sent)), got, &error) &&
              got.display == 4 && got.request_id == id && got.code == chast::DisplayModeCode::Ok && got.reason.empty() &&
              got.modes.size() == 3 && got.modes[0].width == 2560 &&
              got.modes[0].refresh_hz == 165 && got.modes[1].current && !got.modes[2].current,
          "DisplayModes round-trips a list and the current marker");

    chast::DisplayModeList refused;
    refused.display = 1;
    refused.code = chast::DisplayModeCode::NotFound;
    refused.reason = "该输出不支持此模式";
    check(chast::parse_display_modes(payload_of(chast::make_display_modes(refused)), got,
                                     &error) &&
              got.code == chast::DisplayModeCode::NotFound && got.modes.empty() &&
              got.reason == refused.reason,
          "DisplayModes round-trips a refusal with a UTF-8 reason");
    refused.modes = {chast::DisplayModeInfo{1920, 1080, 60, true}};
    check(chast::parse_display_modes(payload_of(chast::make_display_modes(refused)), got,
                                     &error) &&
              got.modes.empty(),
          "the DisplayModes maker drops modes from a refusal");

    std::string long_reason(250, 'a');
    for (int i = 0; i < 10; ++i) {
        long_reason += "显示器";
    }
    refused.reason = long_reason;
    check(chast::parse_display_modes(payload_of(chast::make_display_modes(refused)), got,
                                     &error) &&
              got.reason.size() <= chast::kMaxDisplayModeReason && !got.reason.empty(),
          "an over-long DisplayModes reason is truncated on a character boundary");

    // A maker that is handed more modes than the wire allows stops at the cap.
    chast::DisplayModeList many;
    many.display = 0;
    for (uint16_t i = 0; i < chast::kMaxDisplayModes + 3; ++i) {
        many.modes.push_back(chast::DisplayModeInfo{
            static_cast<uint16_t>(320 + i), 240, 60, false});
    }
    check(chast::parse_display_modes(payload_of(chast::make_display_modes(many)), got, &error) &&
              got.modes.size() == chast::kMaxDisplayModes,
          "DisplayModes caps the list at kMaxDisplayModes");

    std::vector<uint8_t> unknown_code = payload_of(chast::make_display_modes(sent));
    unknown_code[2] = 9;
    check(!chast::parse_display_modes(unknown_code, got, &error),
          "DisplayModes with an unknown code is rejected");
    std::vector<uint8_t> bad_flags = payload_of(chast::make_display_modes(sent));
    bad_flags[13] |= 0x02;  // first entry's flags byte
    check(!chast::parse_display_modes(bad_flags, got, &error),
          "DisplayModes with unknown entry flags is rejected");
    std::vector<uint8_t> empty_mode = payload_of(chast::make_display_modes(sent));
    empty_mode[7] = 0;
    empty_mode[8] = 0;
    check(!chast::parse_display_modes(empty_mode, got, &error),
          "DisplayModes with a zero-sized mode is rejected");
    chast::DisplayModeList two_current = sent;
    two_current.modes[0].current = true;
    check(!chast::parse_display_modes(payload_of(chast::make_display_modes(two_current)), got,
                                      &error),
          "DisplayModes with two current modes is rejected");

    const uint16_t overlong_size = static_cast<uint16_t>(chast::kMaxDisplayModeReason + 1);
    std::vector<uint8_t> overlong(5, 0);
    overlong[3] = static_cast<uint8_t>(overlong_size & 0xFFu);
    overlong[4] = static_cast<uint8_t>(overlong_size >> 8);
    overlong.resize(5 + overlong_size, 'a');
    overlong.push_back(0);
    overlong.push_back(0);
    check(!chast::parse_display_modes(
              payload_of(chast::make_control(chast::ControlType::DisplayModes, overlong)), got,
              &error),
          "DisplayModes with an over-long reason is rejected");
    std::vector<uint8_t> malformed_reason(7, 0);
    malformed_reason[3] = 1;
    malformed_reason[5] = 0xFF;
    check(!chast::parse_display_modes(
              payload_of(chast::make_control(chast::ControlType::DisplayModes,
                                             malformed_reason)),
              got, &error),
          "DisplayModes with a malformed reason is rejected");
    std::vector<uint8_t> too_many(7, 0);
    too_many[5] = static_cast<uint8_t>((chast::kMaxDisplayModes + 1) & 0xFFu);
    too_many[6] = static_cast<uint8_t>((chast::kMaxDisplayModes + 1) >> 8);
    check(!chast::parse_display_modes(
              payload_of(chast::make_control(chast::ControlType::DisplayModes, too_many)), got,
              &error),
          "DisplayModes over the mode cap is rejected");
    std::vector<uint8_t> refused_with_modes = payload_of(chast::make_display_modes(sent));
    refused_with_modes[2] = 1;
    check(!chast::parse_display_modes(refused_with_modes, got, &error),
          "a refused DisplayModes that lists modes is rejected");
    std::vector<uint8_t> truncated_entry = payload_of(chast::make_display_modes(sent));
    truncated_entry.pop_back();
    check(!chast::parse_display_modes(truncated_entry, got, &error),
          "a truncated DisplayModes entry is rejected");
    std::vector<uint8_t> trailing_modes = payload_of(chast::make_display_modes(sent));
    trailing_modes.push_back(0);
    check(!chast::parse_display_modes(trailing_modes, got, &error),
          "DisplayModes with trailing bytes is rejected");

    uint16_t set_display = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t refresh = 0;
    check(chast::parse_set_display_mode(
              payload_of(chast::make_set_display_mode(1, 1920, 1080, 60)), set_display, width,
              height, refresh, &error) &&
              set_display == 1 && width == 1920 && height == 1080 && refresh == 60,
          "SetDisplayMode round-trips a mode");
    std::vector<uint8_t> short_set = payload_of(chast::make_set_display_mode(1, 1920, 1080, 60));
    short_set.pop_back();
    check(!chast::parse_set_display_mode(short_set, set_display, width, height, refresh, &error),
          "short SetDisplayMode is rejected");
    std::vector<uint8_t> empty_set = payload_of(chast::make_set_display_mode(1, 0, 1080, 60));
    check(!chast::parse_set_display_mode(empty_set, set_display, width, height, refresh, &error),
          "SetDisplayMode with an empty picture is rejected");
    std::vector<uint8_t> trailing_set =
        payload_of(chast::make_set_display_mode(1, 1920, 1080, 60));
    trailing_set.push_back(0);
    check(!chast::parse_set_display_mode(trailing_set, set_display, width, height, refresh,
                                         &error),
          "SetDisplayMode with trailing bytes is rejected");

    chast::DisplayModeCode code = chast::DisplayModeCode::Busy;
    std::string reason;
    check(chast::parse_display_mode_result(
              payload_of(chast::make_display_mode_result(
                  3, 2560, 1440, 144, chast::DisplayModeCode::Ok, std::string())),
              set_display, width, height, refresh, code, reason, &error) &&
              set_display == 3 && width == 2560 && height == 1440 && refresh == 144 &&
              code == chast::DisplayModeCode::Ok && reason.empty(),
          "DisplayModeResult round-trips an accepted mode");
    check(chast::parse_display_mode_result(
              payload_of(chast::make_display_mode_result(
                  0, 1920, 1080, 60, chast::DisplayModeCode::Failed, "the driver refused it")),
              set_display, width, height, refresh, code, reason, &error) &&
              code == chast::DisplayModeCode::Failed && reason == "the driver refused it",
          "DisplayModeResult round-trips a failure reason");
    long_reason = std::string(250, 'a') + "分辨率切换失败";
    check(chast::parse_display_mode_result(
              payload_of(chast::make_display_mode_result(
                  0, 1920, 1080, 60, chast::DisplayModeCode::Failed, long_reason)),
              set_display, width, height, refresh, code, reason, &error) &&
              reason.size() <= chast::kMaxDisplayModeReason && !reason.empty(),
          "an over-long DisplayModeResult reason is truncated on a character boundary");
    std::vector<uint8_t> unknown_result = payload_of(chast::make_display_mode_result(
        0, 1920, 1080, 60, chast::DisplayModeCode::Ok, std::string()));
    unknown_result[8] = 9;
    check(!chast::parse_display_mode_result(unknown_result, set_display, width, height, refresh,
                                            code, reason, &error),
          "DisplayModeResult with an unknown code is rejected");
    std::vector<uint8_t> trailing_result = payload_of(chast::make_display_mode_result(
        0, 1920, 1080, 60, chast::DisplayModeCode::Ok, std::string()));
    trailing_result.push_back(0);
    check(!chast::parse_display_mode_result(trailing_result, set_display, width, height, refresh,
                                            code, reason, &error),
          "DisplayModeResult with trailing bytes is rejected");
}

void test_display_control() {
    chast::DisplayControlRequest request;
    for (const auto action : {chast::DisplayControlAction::Query,
                              chast::DisplayControlAction::SetCount,
                              chast::DisplayControlAction::Restore,
                              chast::DisplayControlAction::SelectPrivacy}) {
        const uint8_t value = action == chast::DisplayControlAction::SetCount ? 4 : 0;
        check(chast::parse_display_control(
                  payload_of(chast::make_display_control({action, value})), request) &&
                  request.action == action && request.value == value,
              "display control request round-trips");
    }
    for (const std::vector<uint8_t> invalid :
         {std::vector<uint8_t>{}, {4, 0}, {1, 5}, {3, 2}, {0, 1}, {2, 1}, {1}, {1, 1, 0}}) {
        check(!chast::parse_display_control(invalid, request),
              "invalid display action/value/length rejected");
    }
    chast::DisplayControlState state{true, true, 4, chast::PrivacyImplementation::VirtualDisplay,
                                     chast::DisplayControlCode::Failed, "GPU preflight failed"};
    chast::DisplayControlState decoded;
    state.outputs = {{31, true}, {7, false}};
    check(chast::parse_display_control(payload_of(chast::make_display_control(
              {chast::DisplayControlAction::ToggleOutput, 0, 31})),
              request) &&
              request.target == 31 && request.value == 0,
          "targeted display request carries a stable identity");
    check(chast::make_display_control({chast::DisplayControlAction::ToggleOutput, 1, 0}).empty() &&
              chast::make_display_control({chast::DisplayControlAction::SetCount, 1, 31}).empty(),
          "target is required only for a targeted action");
    for (const std::vector<uint8_t> invalid :
         {std::vector<uint8_t>{5, 0, 0, 0, 0, 0}, {1, 5, 0, 0, 0, 0}, {3, 2, 0, 0, 0, 0},
          {0, 1, 0, 0, 0, 0}, {2, 1, 0, 0, 0, 0}, {4, 2, 1, 0, 0, 0}}) {
        check(!chast::parse_display_control(invalid, request),
              "invalid six-byte display request rejected");
    }
    const auto payload = payload_of(chast::make_display_control_state(state));
    check(chast::parse_display_control_state(payload, decoded) && decoded.supported &&
              decoded.managed && decoded.count == 4 && decoded.privacy == state.privacy &&
              decoded.code == state.code && decoded.reason == state.reason,
          "display result preserves the actual layout and failure");
    check(decoded.outputs.size() == 2 && decoded.outputs[0].id == 31 &&
              decoded.outputs[0].active && decoded.outputs[1].id == 7 &&
              !decoded.outputs[1].active,
          "display identity list survives reordering");
    auto duplicate = state;
    duplicate.outputs[1].id = 31;
    check(chast::make_display_control_state(duplicate).empty(),
          "encoder rejects duplicate output identities");
    auto bad_output = payload;
    const size_t entry = 8 + state.reason.size();
    std::copy(bad_output.begin() + entry, bad_output.begin() + entry + 4,
              bad_output.begin() + entry + 5);
    check(!chast::parse_display_control_state(bad_output, decoded),
          "decoder rejects duplicate output identities");
    bad_output = payload;
    bad_output[entry + 4] = 2;
    check(!chast::parse_display_control_state(bad_output, decoded),
          "decoder rejects an invalid output activation flag");
    for (size_t field = 0; field < 5; ++field) {
        auto invalid = payload;
        invalid[field] = 255;
        check(!chast::parse_display_control_state(invalid, decoded),
              "invalid display state field rejected");
    }
    auto invalid = payload;
    invalid.push_back(0);
    check(!chast::parse_display_control_state(invalid, decoded),
          "trailing display state data rejected");
    invalid = payload;
    invalid[7] = 255;
    check(!chast::parse_display_control_state(invalid, decoded),
          "malformed display UTF-8 rejected");
}

void test_frame_header() {
    chast::FrameHeader sent;
    sent.seq = 42;
    sent.pts_ms = 1234;
    sent.payload_size = 1000;
    sent.payload_crc32 = 0xA5A5F00D;
    sent.width = 1920;
    sent.height = 1080;
    sent.codec = chast::VideoCodec::Hevc;
    sent.keyframe = true;
    sent.idr = true;
    sent.capture_ms = 0x0000ABCDEF123456ull;
    sent.stream_id = 0xAABBCCDD;

    uint8_t bytes[chast::kFrameHeaderSize]{};
    chast::encode_frame_header(sent, bytes);
    chast::FrameHeader got;
    std::string error;
    const bool decoded =
        chast::decode_frame_header(bytes, sizeof(bytes), got, &error);
    check(decoded, "FrameHeader round-trips");
    if (decoded) {
        check(got.seq == sent.seq && got.pts_ms == sent.pts_ms &&
                  got.payload_size == sent.payload_size &&
                  got.payload_crc32 == sent.payload_crc32,
              "FrameHeader keeps its counters");
        check(got.width == sent.width && got.height == sent.height &&
                  got.codec == sent.codec && got.keyframe && got.idr,
              "FrameHeader keeps the picture description");
        check(got.capture_ms == sent.capture_ms,
              "FrameHeader round-trips the 48-bit capture time");
        check(got.stream_id == sent.stream_id, "FrameHeader preserves the independent video stream ID");
    }
    check(sizeof(bytes) == 52, "v54 FrameHeader is 52 bytes");

    sent.capture_ms = 0xFFFFFFFFFFFFull;
    chast::encode_frame_header(sent, bytes);
    check(chast::decode_frame_header(bytes, sizeof(bytes), got, &error) &&
              got.capture_ms == 0xFFFFFFFFFFFFull,
          "FrameHeader carries the largest 48-bit capture time");

    sent.codec = chast::VideoCodec::Av1;
    chast::encode_frame_header(sent, bytes);
    check(chast::decode_frame_header(bytes, sizeof(bytes), got, &error) &&
              got.codec == chast::VideoCodec::Av1,
          "FrameHeader carries AV1");

    sent.codec = chast::VideoCodec::Vp9; sent.chroma = chast::VideoChroma::Yuv444;
    chast::encode_frame_header(sent, bytes);
    check(chast::decode_frame_header(bytes, sizeof(bytes), got, &error) &&
          got.codec == sent.codec && got.chroma == sent.chroma, "FrameHeader carries VP9 I444");
    std::vector<uint8_t> old_version(bytes, bytes + sizeof(bytes));
    old_version[4] = static_cast<uint8_t>(chast::kProtocolVersion - 1);
    old_version[5] = 0;
    check(!chast::decode_frame_header(old_version.data(), old_version.size(), got, &error),
          "FrameHeader from another protocol version is rejected");
    std::vector<uint8_t> unknown_flags(bytes, bytes + sizeof(bytes));
    unknown_flags[6] = 0x04;  // magic(4), version(2), then the flag word
    check(!chast::decode_frame_header(unknown_flags.data(), unknown_flags.size(), got, &error),
          "FrameHeader with unknown flags is rejected");
    std::vector<uint8_t> nonzero_reserved(bytes, bytes + sizeof(bytes));
    nonzero_reserved[47] = 2;
    check(!chast::decode_frame_header(nonzero_reserved.data(), nonzero_reserved.size(), got,
                                      &error),
          "FrameHeader with an unknown chroma is rejected");
    check(!chast::decode_frame_header(bytes, chast::kFrameHeaderSize - 1, got, &error),
          "a short FrameHeader is rejected");
}

void test_audio_header() {
    chast::AudioHeader sent;
    sent.seq = 0x1122334455667788ull;
    sent.pts_ms = 987654;
    sent.capture_ms = 0x0000123456789ABCull;
    sent.payload_size = 411;
    sent.payload_crc32 = 0xBEEF1234;
    sent.sample_rate = 48000;
    sent.frame_samples = chast::kAudioFrameSamples;
    sent.channels = 2;
    sent.codec = chast::AudioCodec::AAC;

    uint8_t bytes[chast::kAudioHeaderSize]{};
    chast::encode_audio_header(sent, bytes);
    check(sizeof(bytes) == 48, "AudioHeader is 48 bytes");
    check(std::memcmp(bytes, "CAUD", 4) == 0, "AudioHeader starts with the audio magic");
    chast::AudioHeader got;
    std::string error;
    const bool decoded = chast::decode_audio_header(bytes, sizeof(bytes), got, &error);
    check(decoded, "AudioHeader round-trips");
    if (decoded) {
        check(got.seq == sent.seq && got.pts_ms == sent.pts_ms &&
                  got.capture_ms == sent.capture_ms,
              "AudioHeader keeps its timestamps");
        check(got.payload_size == sent.payload_size &&
                  got.payload_crc32 == sent.payload_crc32,
              "AudioHeader keeps its payload description");
        check(got.sample_rate == sent.sample_rate && got.frame_samples == sent.frame_samples &&
                  got.channels == sent.channels && got.codec == sent.codec,
              "AudioHeader keeps the audio format");
    }

    sent.capture_ms = 0xFFFFFFFFFFFFFFFFull;
    chast::encode_audio_header(sent, bytes);
    check(chast::decode_audio_header(bytes, sizeof(bytes), got, &error) &&
              got.capture_ms == 0xFFFFFFFFFFFFull,
          "AudioHeader masks the capture time to 48 bits");
    sent.capture_ms = 0x0000123456789ABCull;
    chast::encode_audio_header(sent, bytes);

    auto set_u32 = [](std::vector<uint8_t>& header, size_t at, uint32_t value) {
        for (int i = 0; i < 4; ++i) {
            header[at + i] = static_cast<uint8_t>(value >> (8 * i));
        }
    };
    auto rejects_header = [&](std::vector<uint8_t> header, const char* what) {
        chast::AudioHeader dropped;
        check(!chast::decode_audio_header(header.data(), header.size(), dropped, &error), what);
    };
    const std::vector<uint8_t> wire(bytes, bytes + sizeof(bytes));
    std::vector<uint8_t> bad_magic = wire;
    bad_magic[0] = 'X';
    rejects_header(std::move(bad_magic), "an AudioHeader with bad magic is rejected");
    std::vector<uint8_t> old_version = wire;
    old_version[4] = static_cast<uint8_t>(chast::kProtocolVersion - 1);
    old_version[5] = 0;
    rejects_header(std::move(old_version),
                   "an AudioHeader from another protocol version is rejected");
    std::vector<uint8_t> bad_flags = wire;
    bad_flags[6] = 1;
    rejects_header(std::move(bad_flags), "an AudioHeader with unknown flags is rejected");
    std::vector<uint8_t> no_payload = wire;
    set_u32(no_payload, 32, 0);
    rejects_header(std::move(no_payload), "an AudioHeader without a payload is rejected");
    std::vector<uint8_t> huge_payload = wire;
    set_u32(huge_payload, 32, chast::kMaxAudioPayload + 1);
    rejects_header(std::move(huge_payload), "an oversized audio payload is rejected");
    std::vector<uint8_t> bad_rate = wire;
    set_u32(bad_rate, 40, 4000);
    rejects_header(std::move(bad_rate), "an AudioHeader with an unsupported rate is rejected");
    std::vector<uint8_t> bad_frame = wire;
    bad_frame[44] = 0;
    bad_frame[45] = 0;
    rejects_header(std::move(bad_frame), "an AudioHeader with an empty frame is rejected");
    std::vector<uint8_t> bad_channels = wire;
    bad_channels[46] = 3;
    rejects_header(std::move(bad_channels),
                   "an AudioHeader with an unsupported channel count is rejected");
    check(!chast::decode_audio_header(bytes, chast::kAudioHeaderSize - 1, got, &error),
          "a short AudioHeader is rejected");
}

void test_microphone_stream_header() {
    chast::AudioInfo sent;
    sent.enabled = true;
    sent.codec = chast::AudioCodec::Opus;
    sent.sample_rate = 48000;
    sent.channels = 1;
    sent.frame_samples = chast::kOpusFrameSamples;
    sent.extradata.assign(19, 0);
    std::memcpy(sent.extradata.data(), "OpusHead", 8);
    sent.extradata[8] = 1;
    sent.extradata[9] = 1;
    sent.extradata[10] = 0x38;
    sent.extradata[11] = 0x01;
    sent.extradata[14] = 0x80;
    sent.extradata[15] = 0xBB;

    std::string error;
    const std::vector<uint8_t> wire = chast::make_microphone_stream_header(sent);
    check(wire.size() == chast::kMicrophoneStreamHeaderSize + sent.extradata.size(),
          "the microphone stream header is 20 bytes plus its config");
    check(wire.size() >= 4 && std::memcmp(wire.data(), "CMIC", 4) == 0,
          "the microphone stream header starts with the CMIC magic");
    check(chast::microphone_stream_header_length(wire.data(), wire.size()) == wire.size(),
          "the microphone stream length names the full header");
    check(chast::microphone_stream_header_length(wire.data(),
                                                 chast::kMicrophoneStreamHeaderSize) ==
              wire.size(),
          "the microphone stream length is known before the config arrives");
    check(chast::microphone_stream_header_length(
              wire.data(), chast::kMicrophoneStreamHeaderSize - 1) == 0,
          "the microphone stream length waits for the fixed header");
    std::vector<uint8_t> zero_config = wire;
    std::fill(zero_config.begin() + 16, zero_config.begin() + 18, 0);
    check(chast::microphone_stream_header_length(zero_config.data(), zero_config.size()) == 0,
          "the microphone stream length rejects an empty config");
    std::vector<uint8_t> huge_config = wire;
    huge_config[16] = 0xFF;
    huge_config[17] = 0x00;
    check(chast::microphone_stream_header_length(huge_config.data(), huge_config.size()) == 0,
          "the microphone stream length rejects an oversized config");
    std::vector<uint8_t> no_magic = wire;
    no_magic[0] = 'X';
    check(chast::microphone_stream_header_length(no_magic.data(), no_magic.size()) == 0,
          "the microphone stream length rejects another magic");
    check(chast::make_microphone_stream_header(chast::AudioInfo{}).empty(),
          "the encoder refuses a microphone config that is not Opus at 48 kHz");
    chast::AudioInfo wrong_rate = sent;
    wrong_rate.sample_rate = 44100;
    check(chast::make_microphone_stream_header(wrong_rate).empty(),
          "the encoder refuses a microphone config at another sample rate");

    chast::AudioInfo got;
    size_t consumed = 0;
    const bool parsed = chast::decode_microphone_stream_header(
        wire.data(), wire.size(), got, consumed, &error);
    check(parsed, "the microphone stream header round-trips");
    if (parsed) {
        check(consumed == wire.size() && got.codec == chast::AudioCodec::Opus &&
                  got.sample_rate == sent.sample_rate && got.channels == sent.channels &&
                  got.frame_samples == sent.frame_samples &&
                  got.extradata == sent.extradata,
              "the microphone stream header keeps the encoder description");
    }
    std::vector<uint8_t> with_packet = wire;
    with_packet.push_back(0xAA);
    check(chast::decode_microphone_stream_header(with_packet.data(), with_packet.size(), got,
                                                 consumed, &error) &&
              consumed == wire.size(),
          "the microphone stream header stops before the first audio packet");

    auto set_u16 = [](std::vector<uint8_t>& header, size_t at, uint16_t value) {
        header[at] = static_cast<uint8_t>(value);
        header[at + 1] = static_cast<uint8_t>(value >> 8);
    };
    auto set_u32 = [](std::vector<uint8_t>& header, size_t at, uint32_t value) {
        for (int i = 0; i < 4; ++i) {
            header[at + i] = static_cast<uint8_t>(value >> (8 * i));
        }
    };
    auto rejects_header = [&](std::vector<uint8_t> header, const char* what) {
        chast::AudioInfo dropped;
        size_t dropped_consumed = 0;
        check(!chast::decode_microphone_stream_header(header.data(), header.size(), dropped,
                                                      dropped_consumed, &error),
              what);
    };
    rejects_header(std::vector<uint8_t>(wire.begin(), wire.begin() + 19),
                   "a truncated microphone stream header is rejected");
    std::vector<uint8_t> bad_magic = wire;
    bad_magic[0] = 'X';
    rejects_header(std::move(bad_magic), "a microphone stream header with bad magic is rejected");
    std::vector<uint8_t> old_version = wire;
    old_version[4] = chast::kMicrophoneStreamVersion + 1;
    rejects_header(std::move(old_version),
                   "a microphone stream header from another version is rejected");
    std::vector<uint8_t> aac_codec = wire;
    aac_codec[5] = 1;
    rejects_header(std::move(aac_codec), "a microphone stream using AAC is rejected");
    std::vector<uint8_t> unknown_codec = wire;
    unknown_codec[5] = 3;
    rejects_header(std::move(unknown_codec), "a microphone stream with an unknown codec is rejected");
    std::vector<uint8_t> reserved = wire;
    reserved[6] = 1;
    rejects_header(std::move(reserved),
                   "a microphone stream header with a non-zero reserved field is rejected");
    std::vector<uint8_t> tail_reserved = wire;
    tail_reserved[18] = 1;
    rejects_header(std::move(tail_reserved),
                   "a microphone stream header with a non-zero trailing reserved field is rejected");
    std::vector<uint8_t> bad_rate = wire;
    set_u32(bad_rate, 8, 44100);
    rejects_header(std::move(bad_rate), "a microphone stream at another sample rate is rejected");
    std::vector<uint8_t> bad_channels = wire;
    set_u16(bad_channels, 12, 3);
    rejects_header(std::move(bad_channels),
                   "a microphone stream with an unsupported channel count is rejected");
    std::vector<uint8_t> bad_frame = wire;
    set_u16(bad_frame, 14, chast::kAudioFrameSamples);
    rejects_header(std::move(bad_frame),
                   "a microphone stream with an unsupported frame length is rejected");
    std::vector<uint8_t> no_config = wire;
    set_u16(no_config, 16, 0);
    rejects_header(std::move(no_config), "a microphone stream without its config is rejected");
    std::vector<uint8_t> long_config = wire;
    set_u16(long_config, 16, static_cast<uint16_t>(chast::kMaxAudioExtradata + 1));
    rejects_header(std::move(long_config), "an oversized microphone config is rejected");
    rejects_header(std::vector<uint8_t>(wire.begin(), wire.begin() + 25),
                   "a microphone stream whose config is cut short is rejected");
}

void test_audio_parser() {
    chast::AudioHeader sent;
    sent.seq = 9;
    sent.pts_ms = 160;
    sent.capture_ms = 0x1234;
    sent.sample_rate = 48000;
    sent.frame_samples = chast::kAudioFrameSamples;
    sent.channels = 2;
    const std::vector<uint8_t> body = {0xDE, 0xAD, 0xBE, 0xEF};
    sent.payload_size = static_cast<uint32_t>(body.size());
    sent.payload_crc32 = chast::crc32(body.data(), body.size());
    std::vector<uint8_t> packet(chast::kAudioHeaderSize + body.size());
    chast::encode_audio_header(sent, packet.data());
    std::memcpy(packet.data() + chast::kAudioHeaderSize, body.data(), body.size());

    chast::AudioParser parser;
    std::string error;
    chast::AudioHeader got;
    const uint8_t* payload = nullptr;
    bool split_ok = true;
    // Feed all but the last header byte one at a time.
    for (size_t i = 0; i + 1 < chast::kAudioHeaderSize && split_ok; ++i) {
        split_ok = parser.push(packet.data() + i, 1, &error) &&
                   parser.next(got, &payload, &error) ==
                       chast::AudioParser::Status::Incomplete;
    }
    check(split_ok, "a byte-at-a-time audio header waits for the rest");
    check(parser.push(packet.data() + chast::kAudioHeaderSize - 1,
                      packet.size() - (chast::kAudioHeaderSize - 1), &error),
          "the rest of a split audio packet is accepted");
    check(parser.next(got, &payload, &error) == chast::AudioParser::Status::Packet &&
              got.seq == sent.seq && got.payload_size == body.size() &&
              std::memcmp(payload, body.data(), body.size()) == 0,
          "a split audio packet is reassembled intact");
    parser.consume();
    check(parser.buffered() == 0, "consuming a packet empties the audio parser");

    chast::AudioParser pair;
    std::vector<uint8_t> two = packet;
    two.insert(two.end(), packet.begin(), packet.end());
    check(pair.push(two.data(), two.size(), &error), "two audio packets in one chunk are accepted");
    int packets = 0;
    bool payloads_match = true;
    while (pair.next(got, &payload, &error) == chast::AudioParser::Status::Packet) {
        ++packets;
        payloads_match = payloads_match &&
                         std::memcmp(payload, body.data(), body.size()) == 0;
        pair.consume();
    }
    check(packets == 2 && payloads_match, "both audio packets are yielded in order");

    chast::AudioParser corrupt;
    std::vector<uint8_t> damaged = packet;
    damaged[0] = 'X';
    check(corrupt.push(damaged.data(), damaged.size(), &error),
          "a damaged audio packet reaches the parser");
    check(corrupt.next(got, &payload, &error) == chast::AudioParser::Status::Error,
          "a damaged audio packet is reported as an error");

    chast::AudioParser flooded;
    std::vector<uint8_t> junk(4u * 1024u * 1024u + 1, 0);
    check(!flooded.push(junk.data(), junk.size(), &error),
          "an audio stream buffer past the limit is rejected");
}

void test_latency_probe() {
    std::string error;
    uint64_t sequence = 0;
    const auto receipt = chast::make_video_receipt(0xfedcba9876543210ull);
    check(receipt[6] == static_cast<uint8_t>(chast::ControlType::VideoReceipt) &&
              chast::parse_video_receipt(payload_of(receipt), sequence, &error) &&
              sequence == 0xfedcba9876543210ull,
          "VideoReceipt carries its cumulative 64-bit sequence");
    check(chast::parse_video_receipt(payload_of(chast::make_video_receipt(0)), sequence, &error) && sequence == 0,
          "VideoReceipt accepts the first sequence zero");
    check(!chast::parse_video_receipt(std::vector<uint8_t>(7), sequence, &error) &&
              !chast::parse_video_receipt(std::vector<uint8_t>(9), sequence, &error),
          "VideoReceipt rejects truncated and trailing bytes");
    uint64_t client_us = 0;
    check(chast::parse_latency_probe(
              payload_of(chast::make_latency_probe(0x1122334455667788ull)), client_us,
              &error) &&
              client_us == 0x1122334455667788ull,
          "LatencyProbe round-trips its client timestamp");

    check(!chast::parse_latency_probe(std::vector<uint8_t>(7), client_us, &error),
          "a short LatencyProbe is rejected");
    std::vector<uint8_t> trailing =
        payload_of(chast::make_latency_probe(1));
    trailing.push_back(0);
    check(!chast::parse_latency_probe(trailing, client_us, &error),
          "LatencyProbe with trailing bytes is rejected");

    uint64_t host_recv_us = 0;
    uint64_t host_send_us = 0;
    const std::vector<uint8_t> reply =
        chast::make_latency_reply(10, 20, 25);
    check(chast::parse_latency_reply(payload_of(reply), client_us, host_recv_us,
                                     host_send_us, &error) &&
              client_us == 10 && host_recv_us == 20 && host_send_us == 25,
          "LatencyReply round-trips all three timestamps");
    check(reply.size() == chast::kControlHeaderSize + 24 &&
              reply[6] == static_cast<uint8_t>(chast::ControlType::LatencyReply),
          "LatencyReply names its control type and size");
    check(!chast::parse_latency_reply(payload_of(chast::make_latency_reply(10, 25, 20)),
                                      client_us, host_recv_us, host_send_us, &error),
          "LatencyReply that sends before receiving is rejected");
}

void test_clipboard() {
    std::string error;
    chast::ClipboardFileRead range{17, 93, 2, 0x10000000full, 4096}, parsed_range;
    check(chast::parse_clipboard_file_read(payload_of(chast::make_clipboard_file_read(range)), parsed_range, &error) &&
          parsed_range.generation == 93 && parsed_range.index == 2 && parsed_range.offset == range.offset &&
          parsed_range.length == 4096, "clipboard ranges preserve generation and 64-bit offsets");
    range.length = chast::kMaxClipboardFileRead + 1;
    check(chast::make_clipboard_file_read(range).empty(), "oversized clipboard ranges are refused");
    range.length = 1; range.offset = UINT64_MAX;
    check(chast::make_clipboard_file_read(range).empty(), "overflowing clipboard ranges are refused");
    chast::ClipboardFileData reply{17, 93, true, {0, 1, 255}}, parsed_reply;
    check(chast::parse_clipboard_file_data(payload_of(chast::make_clipboard_file_data(reply)), parsed_reply, &error) &&
          parsed_reply.ok && parsed_reply.generation == 93 && parsed_reply.bytes == reply.bytes,
          "clipboard file data round-trips binary bytes");
    reply.ok = false;
    check(chast::make_clipboard_file_data(reply).empty(), "failed clipboard read cannot carry bytes");
    const std::string text = "hello 剪贴板 😀";
    const std::vector<uint8_t> message = chast::make_clipboard_update(0x1122334455667788ull, text);
    check(message.size() == chast::kControlHeaderSize + 8 + text.size(),
          "ClipboardUpdate carries the sequence and the text");
    check(message.size() > 7 &&
              message[6] == static_cast<uint8_t>(chast::ControlType::ClipboardUpdate),
          "ClipboardUpdate names its control type");
    chast::ClipboardUpdate got;
    check(chast::parse_clipboard_update(payload_of(message), got, &error) &&
              got.seq == 0x1122334455667788ull && got.text == text,
          "ClipboardUpdate round-trips UTF-8 text");

    const std::string largest(chast::kMaxClipboardBytes, 'a');
    check(chast::valid_clipboard_text(largest), "the clipboard length limit is accepted");
    check(chast::parse_clipboard_update(
              payload_of(chast::make_clipboard_update(7, largest)), got, &error) &&
              got.seq == 7 && got.text == largest,
          "a clipboard text at the length limit round-trips");
    check(chast::make_clipboard_update(1, largest + "a").empty(),
          "a text past the length limit is not encoded");

    check(!chast::valid_clipboard_text(""), "an empty clipboard text is rejected");
    check(!chast::valid_clipboard_text(std::string("a\0b", 3)),
          "a clipboard text with NUL is rejected");
    check(!chast::valid_clipboard_text("\x80"), "a lone continuation byte is rejected");
    check(!chast::valid_clipboard_text("\xC0\x80"), "an overlong NUL is rejected");
    check(!chast::valid_clipboard_text("\xE0\x80\x80"), "an overlong three-byte form is rejected");
    check(!chast::valid_clipboard_text("\xED\xA0\x80"), "a UTF-16 surrogate is rejected");
    check(!chast::valid_clipboard_text("\xF4\x90\x80\x80"), "a code point past U+10FFFF is rejected");
    check(!chast::valid_clipboard_text("\xE4\xB8"), "a truncated sequence is rejected");

    check(!chast::parse_clipboard_update(std::vector<uint8_t>(8), got, &error),
          "a ClipboardUpdate without text is rejected");
    std::vector<uint8_t> too_long(8 + chast::kMaxClipboardBytes + 1, 'a');
    check(!chast::parse_clipboard_update(too_long, got, &error),
          "an oversized ClipboardUpdate is rejected");
    std::vector<uint8_t> invalid_utf8{0, 0, 0, 0, 0, 0, 0, 0, 0xED, 0xA0, 0x80};
    check(!chast::parse_clipboard_update(invalid_utf8, got, &error),
          "a ClipboardUpdate with invalid UTF-8 is rejected");
    std::vector<uint8_t> short_message(7, 0);
    check(!chast::parse_clipboard_update(short_message, got, &error),
          "a truncated ClipboardUpdate is rejected");
}

void test_clipboard_files() {
    std::string error;
    std::vector<chast::ClipboardFileEntry> files;
    files.push_back({"报告 2026.pdf", 123456789ull, ""});
    files.push_back({"photo.jpg", 42, "stage-1/photo.jpg"});
    const std::vector<uint8_t> payload = chast::encode_clipboard_file_list(files);
    check(!payload.empty(), "a file list encodes");
    std::vector<chast::ClipboardFileEntry> got;
    check(chast::decode_clipboard_file_list(payload, got, &error) && got.size() == 2 &&
              got[0].name == "报告 2026.pdf" && got[0].size == 123456789ull &&
              got[1].rel_path == "stage-1/photo.jpg",
          "a file list round-trips names, sizes and staging paths");

    std::vector<chast::ClipboardFileEntry> tree;
    tree.push_back({"deep.bin", 7, "clip-folder/sub/deep.bin"});
    const std::vector<uint8_t> tree_payload = chast::encode_clipboard_file_list(tree);
    check(!tree_payload.empty() && chast::decode_clipboard_file_list(tree_payload, got, &error) &&
              got.size() == 1 && got[0].name == "deep.bin" &&
              got[0].rel_path == "clip-folder/sub/deep.bin",
          "a nested folder path round-trips");

    const uint64_t identity = chast::clipboard_file_identity_hash(files);
    check(identity != 0 && identity == chast::clipboard_file_identity_hash(files),
          "the file identity is stable for the same list");
    std::vector<chast::ClipboardFileEntry> moved = files;
    moved[1].rel_path = "stage-2/photo.jpg";
    check(identity != chast::clipboard_file_identity_hash(moved),
          "the file identity covers the folder layout");
    moved = files;
    moved[1].size = 43;
    check(identity != chast::clipboard_file_identity_hash(moved),
          "the file identity covers sizes");
    moved = files;
    std::swap(moved[0], moved[1]);
    check(identity != chast::clipboard_file_identity_hash(moved),
          "the file identity is order sensitive");

    chast::ClipboardContent content;
    chast::ClipboardFormatData entry;
    entry.format = chast::ClipboardFormat::FileList;
    entry.data = payload;
    content.formats.push_back(entry);
    check(chast::valid_clipboard_content(content, &error),
          "a FileList clipboard item validates");
    check(!chast::encode_clipboard_stream(content).empty(),
          "a FileList clipboard stream encodes");
    content.formats.front().data = {0, 0};
    check(!chast::valid_clipboard_content(content, &error),
          "an empty FileList item is rejected");

    check(chast::encode_clipboard_file_list({}).empty(),
          "an empty file list is not encoded");
    std::vector<chast::ClipboardFileEntry> bad;
    bad.push_back({"../escape", 1, ""});
    check(chast::encode_clipboard_file_list(bad).empty(),
          "a file name with a traversal is not encoded");
    bad[0] = {"sub/dir", 1, ""};
    check(chast::encode_clipboard_file_list(bad).empty(),
          "a file name with a separator is not encoded");
    bad[0] = {"C:file", 1, ""};
    check(chast::encode_clipboard_file_list(bad).empty(),
          "a file name with a drive is not encoded");
    bad[0] = {"file", 1, "../up"};
    check(chast::encode_clipboard_file_list(bad).empty(),
          "a staging path with a traversal is not encoded");
    bad[0] = {"file", 1, "/abs"};
    check(chast::encode_clipboard_file_list(bad).empty(),
          "an absolute staging path is not encoded");
    bad[0] = {"file", 1, "ok/./x"};
    check(chast::encode_clipboard_file_list(bad).empty(),
          "a staging path with a dot segment is not encoded");

    std::vector<chast::ClipboardFileEntry> many(
        chast::kMaxClipboardFileEntries + 1, {"file", 0, ""});
    check(chast::encode_clipboard_file_list(many).empty(),
          "too many files are not encoded");
    check(chast::decode_clipboard_file_list(payload, got, &error),
          "a valid file list decodes");

    std::vector<uint8_t> extra = payload;
    extra.push_back(0);
    check(!chast::decode_clipboard_file_list(extra, got, &error),
          "trailing bytes after a file list are rejected");
    check(!chast::decode_clipboard_file_list(std::vector<uint8_t>(1, 0), got, &error),
          "a truncated file list is rejected");
    std::vector<uint8_t> zero_count{0, 0};
    check(!chast::decode_clipboard_file_list(zero_count, got, &error),
          "a zero-entry file list is rejected");
    std::vector<uint8_t> bad_flags = payload;
    // Entry 0 header at offset 2: name length at +0, flags at +2.
    bad_flags[4] = 0x04;
    check(!chast::decode_clipboard_file_list(bad_flags, got, &error),
          "an unknown file-list flag is rejected");

    const std::vector<chast::ClipboardFileEntry> folders = {
        {"empty", 0, "", true}, {"leaf", 0, "tree/nested/leaf", true}, {"zero", 0, "", false}};
    auto folder_payload = chast::encode_clipboard_file_list(folders);
    check(chast::decode_clipboard_file_list(folder_payload, got, &error) && got.size() == 3 &&
              got[0].directory && got[1].directory && !got[2].directory,
          "directory metadata is distinct from zero-byte files");
    auto changed_type = folders; changed_type[0].directory = false;
    check(chast::clipboard_file_identity_hash(changed_type) != chast::clipboard_file_identity_hash(folders),
          "echo identity distinguishes a directory from an empty file");
    check(chast::encode_clipboard_file_list({{"dir", 1, "", true}}).empty(),
          "directory entries cannot carry file bytes");
    folder_payload[10] = 1;
    check(!chast::decode_clipboard_file_list(folder_payload, got, &error),
          "a directory with nonzero size is rejected on receipt");
    check(chast::encode_clipboard_file_list({{"dir", 0, "tree/other", true}}).empty(),
          "directory basename must agree with its path");

    const auto root = chast_test::scratch_directory("chast-clipboard-tree");
    std::error_code ec;
    std::filesystem::create_directories(root / "tree" / "empty" / "leaf", ec);
    std::filesystem::create_directories(root / "standalone", ec);
    { std::ofstream out(root / "tree" / "zero"); }
    std::vector<chast::ClipboardFileEntry> collected;
    std::vector<std::string> paths;
    check(chast::collect_clipboard_files({(root / "tree").string(), (root / "standalone").string()},
                                         collected, paths, &error) &&
              collected.size() == 3 && paths.size() == 3 &&
              std::count_if(collected.begin(), collected.end(), [](const auto& entry) { return entry.directory; }) == 2,
          "collection retains standalone and nested empty directories without inventing file entries");
    check(chast::collect_clipboard_files({(root / "standalone").string()}, collected, paths, &error) &&
              collected.size() == 1 && collected[0].directory,
          "an all-empty-directory copy is a valid clipboard item");
    std::filesystem::remove_all(root, ec);
}

void test_chat() {
    std::string error;
    const std::string text = "请在主机上确认订单 😀\n第二行";
    const std::vector<uint8_t> message = chast::make_chat_message(text);
    check(message.size() == chast::kControlHeaderSize + text.size(),
          "ChatMessage carries the UTF-8 text as its payload");
    check(message.size() > 7 &&
              message[6] == static_cast<uint8_t>(chast::ControlType::ChatMessage),
          "ChatMessage names its control type");
    std::string got;
    check(chast::parse_chat_message(payload_of(message), got, &error) && got == text,
          "ChatMessage round-trips UTF-8 text and newlines");

    const std::string largest(chast::kMaxChatBytes, 'a');
    check(chast::valid_chat_text(largest), "the chat length limit is accepted");
    check(chast::parse_chat_message(payload_of(chast::make_chat_message(largest)), got,
                                    &error) &&
              got == largest,
          "a chat message at the length limit round-trips");
    check(chast::make_chat_message(largest + "a").empty(),
          "a chat message past the length limit is not encoded");
    check(!chast::valid_chat_text(""), "an empty chat message is rejected");
    check(!chast::valid_chat_text(std::string("a\0b", 3)),
          "a chat message with NUL is rejected");
    check(!chast::valid_chat_text("\xED\xA0\x80"), "a chat surrogate is rejected");

    check(!chast::parse_chat_message({}, got, &error),
          "a ChatMessage without text is rejected");
    check(!chast::parse_chat_message(std::vector<uint8_t>(chast::kMaxChatBytes + 1, 'a'),
                                     got, &error),
          "an oversized ChatMessage is rejected");
    check(!chast::parse_chat_message({0xED, 0xA0, 0x80}, got, &error),
          "a ChatMessage with invalid UTF-8 is rejected");
}

void test_text_input() {
    std::string error;
    const std::string text = "订单 #42\n第二行 😀";
    const std::vector<uint8_t> message = chast::make_text_input(text);
    check(message.size() == chast::kControlHeaderSize + text.size(),
          "TextInput carries the UTF-8 text as its payload");
    check(message.size() > 7 &&
              message[6] == static_cast<uint8_t>(chast::ControlType::TextInput),
          "TextInput names its control type");
    std::string got;
    check(chast::parse_text_input(payload_of(message), got, &error) && got == text,
          "TextInput round-trips UTF-8 text and newlines");

    const std::string largest(chast::kMaxTextInputBytes, 'a');
    check(chast::valid_text_input(largest), "the text input length limit is accepted");
    check(chast::parse_text_input(payload_of(chast::make_text_input(largest)), got,
                                  &error) &&
              got == largest,
          "text input at the length limit round-trips");
    check(chast::make_text_input(largest + "a").empty(),
          "text input past the length limit is not encoded");
    check(!chast::valid_text_input(""), "an empty text input is rejected");
    check(!chast::valid_text_input(std::string("a\0b", 3)),
          "a text input with NUL is rejected");
    check(!chast::valid_text_input("\xED\xA0\x80"), "a text input surrogate is rejected");

    check(!chast::parse_text_input({}, got, &error),
          "a TextInput without text is rejected");
    check(!chast::parse_text_input(
              std::vector<uint8_t>(chast::kMaxTextInputBytes + 1, 'a'), got, &error),
          "an oversized TextInput is rejected");
    check(!chast::parse_text_input({0xED, 0xA0, 0x80}, got, &error),
          "a TextInput with invalid UTF-8 is rejected");
}

void test_port_forward() {
    std::string error;
    chast::PortForwardRequest request;
    request.forward_id = 7;
    request.host = "127.0.0.1";
    request.port = 3389;
    const std::vector<uint8_t> encoded = chast::make_port_forward_request(request);
    check(!encoded.empty() &&
              encoded[6] == static_cast<uint8_t>(chast::ControlType::PortForwardRequest),
          "PortForwardRequest names its control type");
    chast::PortForwardRequest got;
    check(chast::parse_port_forward_request(payload_of(encoded), got, &error) &&
              got.forward_id == 7 && got.host == "127.0.0.1" && got.port == 3389,
          "PortForwardRequest round-trips its target");
    chast::PortForwardRequest utf8;
    utf8.forward_id = 1;
    utf8.host = "网关.local";
    utf8.port = 22;
    check(chast::parse_port_forward_request(
              payload_of(chast::make_port_forward_request(utf8)), got, &error) &&
              got.host == "网关.local",
          "PortForwardRequest carries a UTF-8 host");

    chast::PortForwardRequest bad = request;
    bad.forward_id = 0;
    check(chast::make_port_forward_request(bad).empty(),
          "a port forward without an id is not encoded");
    bad = request;
    bad.port = 0;
    check(chast::make_port_forward_request(bad).empty(),
          "a port forward to port 0 is not encoded");
    bad = request;
    bad.host.clear();
    check(chast::make_port_forward_request(bad).empty(),
          "a port forward without a host is not encoded");
    bad.host = std::string(400, 'a');
    check(chast::make_port_forward_request(bad).empty(),
          "an oversized port-forward host is not encoded");
    std::vector<uint8_t> trailing = payload_of(encoded);
    trailing.push_back(0);
    check(!chast::parse_port_forward_request(trailing, got, &error),
          "PortForwardRequest with trailing bytes is rejected");
    std::vector<uint8_t> no_host = payload_of(encoded);
    no_host[6] = 0;
    no_host[7] = 0;
    check(!chast::parse_port_forward_request(no_host, got, &error),
          "PortForwardRequest with an empty host is rejected");

    chast::PortForwardResult result;
    result.forward_id = 7;
    result.code = chast::PortForwardCode::Refused;
    result.reason = "port forwarding is disabled";
    chast::PortForwardResult result_out;
    check(chast::parse_port_forward_result(
              payload_of(chast::make_port_forward_result(result)), result_out, &error) &&
              result_out.forward_id == 7 && result_out.code == chast::PortForwardCode::Refused &&
              result_out.reason == result.reason,
          "PortForwardResult round-trips a refusal with its reason");
    std::vector<uint8_t> unknown = payload_of(chast::make_port_forward_result(result));
    unknown[4] = 9;
    check(!chast::parse_port_forward_result(unknown, result_out, &error),
          "PortForwardResult with an unknown code is rejected");
    result.reason = std::string(400, 'x');
    check(chast::parse_port_forward_result(
              payload_of(chast::make_port_forward_result(result)), result_out, &error) &&
              result_out.reason.size() == chast::kMaxPortForwardReasonBytes,
          "PortForwardResult truncates an oversized reason");

    chast::PortForwardStop stop;
    stop.forward_id = 7;
    stop.code = chast::PortForwardCode::Cancelled;
    chast::PortForwardStop stop_out;
    check(chast::parse_port_forward_stop(
              payload_of(chast::make_port_forward_stop(stop)), stop_out, &error) &&
              stop_out.forward_id == 7 &&
              stop_out.code == chast::PortForwardCode::Cancelled,
          "PortForwardStop round-trips");

    const std::vector<uint8_t> header = chast::make_port_forward_stream_header(7, 42);
    check(header.size() == chast::kPortForwardStreamHeaderSize &&
              std::memcmp(header.data(), chast::kPortForwardStreamMagic, 4) == 0 &&
              header[4] == chast::kPortForwardStreamVersion,
          "the CPFW header carries its magic and version");
    chast::PortForwardStreamHeader decoded;
    check(chast::decode_port_forward_stream_header(header.data(), header.size(), decoded,
                                                   &error) &&
              decoded.forward_id == 7 && decoded.connection_id == 42,
          "the CPFW header round-trips its ids");
    check(chast::make_port_forward_stream_header(0, 42).empty(),
          "a CPFW header without a forward id is not encoded");
    check(chast::make_port_forward_stream_header(7, 0).empty(),
          "a CPFW header without a connection id is not encoded");
    std::vector<uint8_t> bad_header = header;
    bad_header[4] = 2;
    check(!chast::decode_port_forward_stream_header(bad_header.data(), bad_header.size(),
                                                    decoded, &error),
          "a CPFW header with an unknown version is rejected");
    bad_header = header;
    bad_header[5] = 1;
    check(!chast::decode_port_forward_stream_header(bad_header.data(), bad_header.size(),
                                                    decoded, &error),
          "a CPFW header with a reserved byte is rejected");
    bad_header = header;
    bad_header[8] = bad_header[9] = bad_header[10] = bad_header[11] = 0;
    check(!chast::decode_port_forward_stream_header(bad_header.data(), bad_header.size(),
                                                    decoded, &error),
          "a CPFW header with a zero forward id is rejected");
    check(!chast::decode_port_forward_stream_header(header.data(), 15, decoded, &error),
          "a truncated CPFW header is rejected");
}

void test_terminal() {
    std::string error;
    chast::TerminalRequest request;
    request.terminal_id = 3;
    request.columns = 100;
    request.rows = 30;
    const std::vector<uint8_t> encoded = chast::make_terminal_request(request);
    check(!encoded.empty() &&
              encoded[6] == static_cast<uint8_t>(chast::ControlType::TerminalRequest),
          "TerminalRequest names its control type");
    chast::TerminalRequest got;
    check(chast::parse_terminal_request(payload_of(encoded), got, &error) &&
              got.terminal_id == 3 && got.columns == 100 && got.rows == 30 &&
              got.flags == 0 && got.service_id == 0,
          "TerminalRequest round-trips its size, flags and service id");

    chast::TerminalRequest persist = request;
    persist.flags = chast::kTerminalRequestPersist;
    chast::TerminalRequest persist_got;
    check(chast::parse_terminal_request(payload_of(chast::make_terminal_request(persist)),
                                        persist_got, &error) &&
              persist_got.flags == chast::kTerminalRequestPersist &&
              persist_got.service_id == 0,
          "TerminalRequest round-trips the persist flag");

    chast::TerminalRequest attach = request;
    attach.flags = chast::kTerminalRequestAttach;
    attach.service_id = 77;
    chast::TerminalRequest attach_got;
    check(chast::parse_terminal_request(payload_of(chast::make_terminal_request(attach)),
                                        attach_got, &error) &&
              attach_got.flags == chast::kTerminalRequestAttach &&
              attach_got.service_id == 77,
          "TerminalRequest round-trips an attach with its service id");
    check(chast::make_terminal_request(attach).size() ==
              chast::kControlHeaderSize + 13,
          "a v42 TerminalRequest is 13 payload bytes plus the control header");

    chast::TerminalRequest bad_attach = request;
    bad_attach.flags = chast::kTerminalRequestAttach;
    check(chast::make_terminal_request(bad_attach).empty(),
          "an attach without a service id is not encoded");
    chast::TerminalRequest stray_service = request;
    stray_service.service_id = 77;
    check(chast::make_terminal_request(stray_service).empty(),
          "a service id without the attach flag is not encoded");
    chast::TerminalRequest both = request;
    both.flags = chast::kTerminalRequestPersist | chast::kTerminalRequestAttach;
    both.service_id = 77;
    check(chast::make_terminal_request(both).empty(),
          "persist and attach together are not encoded");
    chast::TerminalRequest bad = request;
    bad.terminal_id = 0;
    check(chast::make_terminal_request(bad).empty(),
          "a terminal request without an id is not encoded");
    bad = request;
    bad.columns = 0;
    check(chast::make_terminal_request(bad).empty(),
          "a terminal request with zero columns is not encoded");
    bad = request;
    bad.rows = chast::kMaxTerminalRows + 1;
    check(chast::make_terminal_request(bad).empty(),
          "a terminal request above the row limit is not encoded");
    check(!chast::valid_terminal_size(0, 24) && !chast::valid_terminal_size(80, 0) &&
              !chast::valid_terminal_size(chast::kMaxTerminalColumns + 1, 24) &&
              chast::valid_terminal_size(80, 24),
          "valid_terminal_size enforces the console range");
    std::vector<uint8_t> trailing = payload_of(encoded);
    trailing.push_back(0);
    check(!chast::parse_terminal_request(trailing, got, &error),
          "TerminalRequest with trailing bytes is rejected");

    chast::TerminalResult result;
    result.terminal_id = 3;
    result.code = chast::TerminalCode::Failed;
    result.reason = "ConPTY is unavailable";
    chast::TerminalResult result_out;
    check(chast::parse_terminal_result(
              payload_of(chast::make_terminal_result(result)), result_out, &error) &&
              result_out.terminal_id == 3 && result_out.code == chast::TerminalCode::Failed &&
              result_out.reason == result.reason && result_out.service_id == 0,
          "TerminalResult round-trips a failure with its reason");
    // v42: terminal id, service id, code, reason length and text.
    std::vector<uint8_t> unknown = payload_of(chast::make_terminal_result(result));
    unknown[8] = 9;
    check(!chast::parse_terminal_result(unknown, result_out, &error),
          "TerminalResult with an unknown code is rejected");

    chast::TerminalResult opened;
    opened.terminal_id = 4;
    opened.service_id = 900;
    opened.code = chast::TerminalCode::Ok;
    chast::TerminalResult opened_got;
    check(chast::parse_terminal_result(payload_of(chast::make_terminal_result(opened)),
                                       opened_got, &error) &&
              opened_got.service_id == 900 && opened_got.code == chast::TerminalCode::Ok,
          "TerminalResult keeps the service id of a persistent console");
    chast::TerminalResult missed = opened;
    missed.code = chast::TerminalCode::NotFound;
    check(chast::make_terminal_result(missed).empty(),
          "an error TerminalResult may not carry a service id");
    result.reason = std::string(400, 'x');
    check(chast::parse_terminal_result(payload_of(chast::make_terminal_result(result)),
                                       result_out, &error) &&
              result_out.reason.size() == chast::kMaxTerminalReasonBytes,
          "TerminalResult truncates an oversized reason");

    chast::TerminalStop stop;
    stop.terminal_id = 3;
    stop.code = chast::TerminalCode::Cancelled;
    chast::TerminalStop stop_out;
    check(chast::parse_terminal_stop(payload_of(chast::make_terminal_stop(stop)), stop_out,
                                     &error) &&
              stop_out.terminal_id == 3 &&
              stop_out.code == chast::TerminalCode::Cancelled,
          "TerminalStop round-trips");

    chast::TerminalSize size;
    check(chast::parse_terminal_resize(
              payload_of(chast::make_terminal_resize(3, 120, 40)), size, &error) &&
              size.terminal_id == 3 && size.columns == 120 && size.rows == 40,
          "TerminalResize round-trips its size");
    check(chast::make_terminal_resize(0, 80, 24).empty(),
          "a resize without an id is not encoded");
    check(chast::make_terminal_resize(3, 0, 24).empty(),
          "a resize with zero columns is not encoded");

    const std::vector<uint8_t> header = chast::make_terminal_stream_header(3);
    check(header.size() == chast::kTerminalStreamHeaderSize &&
              std::memcmp(header.data(), chast::kTerminalStreamMagic, 4) == 0 &&
              header[4] == chast::kTerminalStreamVersion,
          "the CTTY header carries its magic and version");
    chast::TerminalStreamHeader decoded;
    check(chast::decode_terminal_stream_header(header.data(), header.size(), decoded, &error) &&
              decoded.terminal_id == 3,
          "the CTTY header round-trips its id");
    check(chast::make_terminal_stream_header(0).empty(),
          "a CTTY header without an id is not encoded");
    std::vector<uint8_t> bad_header = header;
    bad_header[4] = 2;
    check(!chast::decode_terminal_stream_header(bad_header.data(), bad_header.size(), decoded,
                                                &error),
          "a CTTY header with an unknown version is rejected");
    bad_header = header;
    bad_header[12] = 1;
    check(!chast::decode_terminal_stream_header(bad_header.data(), bad_header.size(), decoded,
                                                &error),
          "a CTTY header with a non-zero tail is rejected");
    bad_header = header;
    bad_header[8] = bad_header[9] = bad_header[10] = bad_header[11] = 0;
    check(!chast::decode_terminal_stream_header(bad_header.data(), bad_header.size(), decoded,
                                                &error),
          "a CTTY header with a zero id is rejected");
    check(!chast::decode_terminal_stream_header(header.data(), 15, decoded, &error),
          "a truncated CTTY header is rejected");
}

void test_camera() {
    std::string error;
    const std::vector<uint8_t> request = chast::make_camera_list_request();
    check(request.size() == chast::kControlHeaderSize &&
              request[6] == static_cast<uint8_t>(chast::ControlType::ListCameras),
          "ListCameras names its control type and carries no payload");
    check(chast::parse_camera_list_request(payload_of(request), &error),
          "ListCameras round-trips empty");
    check(!chast::parse_camera_list_request({0}, &error),
          "ListCameras with a payload is rejected");

    chast::CameraList list;
    chast::CameraDescription front;
    front.id = 1;
    front.name = "Integrated Camera";
    front.is_default = true;
    chast::CameraDescription rear;
    rear.id = 2;
    rear.name = "USB Webcam";
    list.cameras = {front, rear};
    chast::CameraList got;
    const auto encoded = chast::make_camera_list(list);
    check(!encoded.empty() && chast::parse_camera_list(payload_of(encoded), got, &error) &&
              got.code == chast::CameraCode::Ok && got.cameras.size() == 2 &&
              got.cameras[0].id == 1 && got.cameras[0].name == front.name &&
              got.cameras[0].is_default && got.cameras[1].id == 2 &&
              !got.cameras[1].is_default,
          "CameraList round-trips ids, names and the default flag");

    chast::CameraList bad = list;
    bad.cameras[1].id = 1;
    check(chast::make_camera_list(bad).empty(), "duplicate camera ids are not encoded");
    bad = list;
    bad.cameras[0].id = 0;
    check(chast::make_camera_list(bad).empty(), "a camera id of 0 is not encoded");
    bad = list;
    bad.cameras[0].name.assign(chast::kMaxCameraNameBytes + 1, 'x');
    check(chast::make_camera_list(bad).empty(), "an over-long camera name is not encoded");
    bad = list;
    bad.code = chast::CameraCode::Refused;
    bad.reason = "cameras are off";
    chast::CameraList refused;
    check(chast::parse_camera_list(payload_of(chast::make_camera_list(bad)), refused, &error) &&
              refused.code == chast::CameraCode::Refused && refused.cameras.empty() &&
              refused.reason == bad.reason,
          "a refused CameraList drops the cameras and keeps the reason");
    std::vector<uint8_t> unknown = payload_of(encoded);
    unknown[4] = 9;
    check(!chast::parse_camera_list(unknown, got, &error),
          "CameraList with an unknown code is rejected");

    uint16_t camera_id = 0;
    check(chast::parse_camera_start(payload_of(chast::make_camera_start(2)), camera_id, &error) &&
              camera_id == 2,
          "StartCamera round-trips its id");
    check(chast::make_camera_start(0).empty(), "StartCamera with id 0 is not encoded");
    check(chast::make_camera_stop(0).empty(), "StopCamera with id 0 is not encoded");
    check(chast::parse_camera_stop(payload_of(chast::make_camera_stop(2)), camera_id, &error) &&
              camera_id == 2,
          "StopCamera round-trips its id");

    chast::CameraResult result;
    result.camera_id = 2;
    result.code = chast::CameraCode::Busy;
    result.reason = "the other camera is still open";
    chast::CameraResult result_out;
    check(chast::parse_camera_result(payload_of(chast::make_camera_result(result)), result_out,
                                     &error) &&
              result_out.camera_id == 2 && result_out.code == chast::CameraCode::Busy &&
              result_out.reason == result.reason,
          "CameraResult round-trips a refusal with its reason");

    const std::vector<uint8_t> header = chast::make_camera_stream_header(2);
    check(header.size() == chast::kCameraStreamHeaderSize &&
              std::memcmp(header.data(), chast::kCameraStreamMagic, 4) == 0 &&
              header[4] == chast::kCameraStreamVersion,
          "the CCAM header carries its magic and version");
    chast::CameraStreamHeader decoded;
    check(chast::decode_camera_stream_header(header.data(), header.size(), decoded, &error) &&
              decoded.camera_id == 2,
          "the CCAM header round-trips its id");
    check(chast::make_camera_stream_header(0).empty(),
          "a CCAM header without an id is not encoded");
    std::vector<uint8_t> bad_header = header;
    bad_header[5] = 1;
    check(!chast::decode_camera_stream_header(bad_header.data(), bad_header.size(), decoded,
                                              &error),
          "a CCAM header with non-zero reserved bytes is rejected");
    bad_header = header;
    bad_header[8] = bad_header[9] = 0;
    check(!chast::decode_camera_stream_header(bad_header.data(), bad_header.size(), decoded,
                                              &error),
          "a CCAM header with a zero id is rejected");
    check(!chast::decode_camera_stream_header(header.data(), 15, decoded, &error),
          "a truncated CCAM header is rejected");
}

void test_voice_call() {
    std::string error;
    chast::VoiceCallRequest request;
    request.request_id = 42;
    const std::vector<uint8_t> encoded_request = chast::make_voice_call_request(request);
    check(!encoded_request.empty() &&
              encoded_request[6] == static_cast<uint8_t>(chast::ControlType::VoiceCallRequest),
          "VoiceCallRequest names its control type");
    chast::VoiceCallRequest request_out;
    check(chast::parse_voice_call_request(payload_of(encoded_request), request_out, &error) &&
              request_out.request_id == 42 && request_out.connect,
          "VoiceCallRequest round-trips a start");
    request.connect = false;
    check(chast::parse_voice_call_request(
              payload_of(chast::make_voice_call_request(request)), request_out, &error) &&
              !request_out.connect,
          "VoiceCallRequest round-trips a stop");
    request.request_id = 0;
    check(chast::make_voice_call_request(request).empty(),
          "VoiceCallRequest with request id 0 is not encoded");
    std::vector<uint8_t> bad_flags = payload_of(encoded_request);
    bad_flags[0] = 0x80;
    check(!chast::parse_voice_call_request(bad_flags, request_out, &error),
          "VoiceCallRequest with unknown flags is rejected");

    chast::AudioInfo info;
    info.enabled = true;
    info.codec = chast::AudioCodec::Opus;
    info.sample_rate = 48000;
    info.channels = 1;
    info.frame_samples = chast::kOpusFrameSamples;
    info.extradata.assign(19, 0);
    std::memcpy(info.extradata.data(), "OpusHead", 8);
    info.extradata[8] = 1;
    info.extradata[9] = 1;
    info.extradata[10] = 0x38;
    info.extradata[11] = 0x01;
    info.extradata[14] = 0x80;
    info.extradata[15] = 0xBB;

    chast::VoiceCallResponse response;
    response.request_id = 42;
    response.audio = info;
    chast::VoiceCallResponse response_out;
    check(chast::parse_voice_call_response(
              payload_of(chast::make_voice_call_response(response)), response_out, &error) &&
              response_out.request_id == 42 && response_out.code == chast::VoiceCallCode::Ok &&
              response_out.audio.enabled &&
              response_out.audio.codec == chast::AudioCodec::Opus &&
              response_out.audio.sample_rate == 48000 && response_out.audio.channels == 1 &&
              response_out.audio.frame_samples == chast::kOpusFrameSamples &&
              response_out.audio.extradata == info.extradata,
          "VoiceCallResponse round-trips the accepted microphone format");

    chast::VoiceCallResponse refused;
    refused.request_id = 42;
    refused.code = chast::VoiceCallCode::Refused;
    refused.reason = "the operator did not grant the microphone";
    check(chast::parse_voice_call_response(
              payload_of(chast::make_voice_call_response(refused)), response_out, &error) &&
              response_out.code == chast::VoiceCallCode::Refused &&
              response_out.reason == refused.reason && !response_out.audio.enabled,
          "VoiceCallResponse round-trips a refusal");
    chast::VoiceCallResponse no_format;
    no_format.request_id = 42;
    check(chast::make_voice_call_response(no_format).empty(),
          "an Ok VoiceCallResponse needs a microphone format");
    std::vector<uint8_t> bad_code =
        payload_of(chast::make_voice_call_response(refused));
    bad_code[8] = 9;
    check(!chast::parse_voice_call_response(bad_code, response_out, &error),
          "VoiceCallResponse with an unknown code is rejected");
    std::vector<uint8_t> bad_rate =
        payload_of(chast::make_voice_call_response(response));
    bad_rate[13] = 0x00;
    check(!chast::parse_voice_call_response(bad_rate, response_out, &error),
          "VoiceCallResponse with a non-voice sample rate is rejected");

    chast::AudioHeader header;
    header.seq = 7;
    header.pts_ms = 900;
    header.capture_ms = 1234;
    header.sample_rate = 48000;
    header.frame_samples = chast::kOpusFrameSamples;
    header.channels = 1;
    header.codec = chast::AudioCodec::Opus;
    const std::vector<uint8_t> opus(60, 0xA5);
    const std::vector<uint8_t> wire =
        chast::make_voice_audio(header, opus.data(), opus.size());
    check(!wire.empty() &&
              wire[6] == static_cast<uint8_t>(chast::ControlType::VoiceAudio),
          "VoiceAudio names its control type");
    chast::AudioHeader header_out;
    const uint8_t* audio = nullptr;
    size_t audio_size = 0;
    check(chast::parse_voice_audio(payload_of(wire), header_out, &audio, audio_size, &error) &&
              header_out.seq == 7 && header_out.pts_ms == 900 &&
              header_out.capture_ms == 1234 &&
              header_out.payload_size == opus.size() && audio_size == opus.size() &&
              std::memcmp(audio, opus.data(), opus.size()) == 0,
          "VoiceAudio round-trips a header and its Opus packet");
    std::vector<uint8_t> tampered = payload_of(wire);
    tampered.back() ^= 0x01;
    check(!chast::parse_voice_audio(tampered, header_out, &audio, audio_size, &error),
          "VoiceAudio with a broken payload CRC is rejected");
    check(chast::make_voice_audio(header, nullptr, 12).empty(),
          "VoiceAudio without a payload is not encoded");
    header.codec = chast::AudioCodec::AAC;
    check(chast::make_voice_audio(header, opus.data(), opus.size()).empty(),
          "VoiceAudio only encodes Opus");
    check(!chast::parse_voice_audio(std::vector<uint8_t>(chast::kAudioHeaderSize, 0),
                                    header_out, &audio, audio_size, &error),
          "VoiceAudio without a packet is rejected");
}

void test_screenshot_messages() {
    std::string error;
    chast::ScreenshotRequest request;
    request.request_id = 7;
    const std::vector<uint8_t> encoded = chast::make_screenshot_request(request);
    check(!encoded.empty() &&
              encoded[6] == static_cast<uint8_t>(chast::ControlType::ScreenshotRequest),
          "ScreenshotRequest names its control type");
    chast::ScreenshotRequest request_out;
    check(chast::parse_screenshot_request(payload_of(encoded), request_out, &error) &&
              request_out.request_id == 7 && request_out.stream_id == chast::kScreenshotCurrentStream,
          "ScreenshotRequest round-trips the focused stream");
    request.stream_id = 3;
    check(chast::parse_screenshot_request(
              payload_of(chast::make_screenshot_request(request)), request_out, &error) &&
              request_out.stream_id == 3,
          "ScreenshotRequest round-trips an explicit stream");
    request.request_id = 0;
    check(chast::make_screenshot_request(request).empty(),
          "ScreenshotRequest with request id 0 is not encoded");
    std::vector<uint8_t> reserved = payload_of(encoded);
    reserved[15] = 1;
    check(!chast::parse_screenshot_request(reserved, request_out, &error),
          "ScreenshotRequest with non-zero reserved bytes is rejected");
    check(!chast::parse_screenshot_request(std::vector<uint8_t>(8, 0), request_out, &error),
          "a truncated ScreenshotRequest is rejected");

    const uint32_t total = chast::kScreenshotChunkBytes * 2 + 10;
    chast::ScreenshotResponse first;
    first.request_id = 7;
    first.stream_id = 3;
    first.width = 3840;
    first.height = 2160;
    first.total = total;
    first.index = 0;
    first.count = 3;
    first.data.assign(chast::kScreenshotChunkBytes, 0x5A);
    chast::ScreenshotResponse response_out;
    check(chast::parse_screenshot_response(
              payload_of(chast::make_screenshot_response(first)), response_out, &error) &&
              response_out.request_id == 7 && response_out.stream_id == 3 &&
              response_out.width == 3840 && response_out.height == 2160 &&
              response_out.total == total && response_out.index == 0 &&
              response_out.count == 3 && response_out.data == first.data &&
              response_out.code == chast::ScreenshotCode::Ok,
          "ScreenshotResponse round-trips the first slice");
    chast::ScreenshotResponse last = first;
    last.index = 2;
    last.data.assign(10, 0x11);
    check(chast::parse_screenshot_response(
              payload_of(chast::make_screenshot_response(last)), response_out, &error) &&
              response_out.index == 2 && response_out.data.size() == 10,
          "ScreenshotResponse round-trips a short final slice");
    chast::ScreenshotResponse wrong_slice = first;
    wrong_slice.data.assign(100, 0);
    check(chast::make_screenshot_response(wrong_slice).empty(),
          "a ScreenshotResponse slice must fill its chunk");
    chast::ScreenshotResponse bad_count = first;
    bad_count.count = 4;
    check(chast::make_screenshot_response(bad_count).empty(),
          "a ScreenshotResponse chunk count must cover the PNG size");
    chast::ScreenshotResponse too_large = first;
    too_large.total = chast::kMaxScreenshotBytes + 1;
    too_large.count = (too_large.total + chast::kScreenshotChunkBytes - 1) /
                      chast::kScreenshotChunkBytes;
    check(chast::make_screenshot_response(too_large).empty(),
          "a ScreenshotResponse above the size bound is not encoded");

    chast::ScreenshotResponse denied;
    denied.request_id = 7;
    denied.code = chast::ScreenshotCode::Denied;
    denied.reason = "the display is not being streamed to this viewer";
    check(chast::parse_screenshot_response(
              payload_of(chast::make_screenshot_response(denied)), response_out, &error) &&
              response_out.code == chast::ScreenshotCode::Denied &&
              response_out.reason == denied.reason && response_out.data.empty() &&
              response_out.total == 0,
          "ScreenshotResponse round-trips a refusal");
    chast::ScreenshotResponse with_pixels = denied;
    with_pixels.total = 100;
    with_pixels.count = 1;
    with_pixels.data.assign(100, 0);
    check(chast::make_screenshot_response(with_pixels).empty(),
          "a refused ScreenshotResponse carries no picture");
    std::vector<uint8_t> bad_code = payload_of(chast::make_screenshot_response(denied));
    bad_code[8] = 9;
    check(!chast::parse_screenshot_response(bad_code, response_out, &error),
          "ScreenshotResponse with an unknown code is rejected");
    std::vector<uint8_t> trailing = payload_of(chast::make_screenshot_response(denied));
    trailing.push_back(0);
    check(!chast::parse_screenshot_response(trailing, response_out, &error),
          "ScreenshotResponse with trailing bytes is rejected");
    chast::ScreenshotResponse long_reason = denied;
    long_reason.reason.assign(chast::kMaxScreenshotReasonBytes + 40, 'x');
    check(chast::parse_screenshot_response(
              payload_of(chast::make_screenshot_response(long_reason)), response_out, &error) &&
              response_out.reason.size() == chast::kMaxScreenshotReasonBytes,
          "ScreenshotResponse truncates an overlong reason");
}

void test_cursor_update() {
    std::string error;
    chast::CursorUpdate update;
    update.visible = true;
    update.x = 1280;
    update.y = -40;
    update.hotspot_x = 3;
    update.hotspot_y = 5;
    update.width = 8;
    update.height = 6;
    update.shape_id = 0x1F2E3D4C5B6A7980ull & ((1ull << 53) - 1);
    update.sprite.assign(static_cast<size_t>(update.width) * update.height * 4u, 0x40);
    const std::vector<uint8_t> message = chast::make_cursor_update(update);
    check(message.size() == chast::kControlHeaderSize + 26 + update.sprite.size(),
          "CursorUpdate carries a fixed header and the sprite");
    check(message.size() > 7 &&
              message[6] == static_cast<uint8_t>(chast::ControlType::CursorUpdate),
          "CursorUpdate names its control type");
    chast::CursorUpdate got;
    check(chast::parse_cursor_update(payload_of(message), got, &error) &&
              got.visible && got.x == 1280 && got.y == -40 && got.hotspot_x == 3 &&
              got.hotspot_y == 5 && got.shape_id == update.shape_id &&
              got.width == 8 && got.height == 6 && got.sprite == update.sprite,
          "CursorUpdate round-trips the sprite and the position");

    chast::CursorUpdate moved = update;
    moved.sprite.clear();
    moved.x = 4;
    const std::vector<uint8_t> move_message = chast::make_cursor_update(moved);
    check(move_message.size() == chast::kControlHeaderSize + 26,
          "a position-only CursorUpdate carries no image");
    check(chast::parse_cursor_update(payload_of(move_message), got, &error) && got.sprite.empty() &&
              got.x == 4 && got.width == 8,
          "a position-only CursorUpdate round-trips the shape id and size");

    chast::CursorUpdate hidden;
    check(chast::parse_cursor_update(
              payload_of(chast::make_cursor_update(hidden)), got, &error) &&
              !got.visible && got.shape_id == 0 && got.width == 0,
          "a hidden CursorUpdate round-trips");

    chast::CursorUpdate bad = update;
    bad.sprite.pop_back();
    check(chast::make_cursor_update(bad).empty(),
          "a sprite that does not match its size is not encoded");
    bad = update;
    bad.shape_id = 0;
    check(chast::make_cursor_update(bad).empty(), "a sprite without an id is not encoded");
    bad = update;
    bad.width = chast::kMaxCursorSize + 1;
    check(chast::make_cursor_update(bad).empty(), "an oversized sprite is not encoded");

    std::vector<uint8_t> payload;
    payload.resize(12);
    check(!chast::parse_cursor_update(payload, got, &error),
          "a truncated CursorUpdate is rejected");
    payload = payload_of(chast::make_cursor_update(update));
    std::vector<uint8_t> trailing = payload;
    trailing.push_back(0);
    check(!chast::parse_cursor_update(trailing, got, &error),
          "a CursorUpdate with trailing bytes is rejected");
    payload[1] = 2;
    check(!chast::parse_cursor_update(payload, got, &error),
          "a CursorUpdate with unknown flags is rejected");
    payload[1] = 0;
    payload[10] = 9;  // hotspot_x past an 8-pixel-wide sprite
    check(!chast::parse_cursor_update(payload, got, &error),
          "a hotspot outside the sprite is rejected");

    chast::DisplayCursorUpdate display{0xffffffffu, update}, display_got;
    const auto display_message = chast::make_display_cursor_update(display);
    payload = payload_of(display_message);
    check(chast::parse_display_cursor_update(payload, display_got, &error) &&
          display_got.stream_id == display.stream_id && display_got.cursor.sprite == update.sprite &&
          display_got.cursor.y == -40 && display_got.cursor.hotspot_y == 5,
          "display cursor preserves stream identity, source coordinates and shape");
    bool truncations_rejected = true;
    for (size_t length = 0; length < payload.size(); ++length)
        truncations_rejected &= !chast::parse_display_cursor_update(
            {payload.begin(), payload.begin() + length}, display_got, &error);
    check(truncations_rejected, "display cursor rejects every truncated message");
    payload.push_back(0);
    check(!chast::parse_display_cursor_update(payload, display_got, &error),
          "display cursor rejects trailing bytes");
    payload = payload_of(message);
    std::fill(payload.begin() + 14, payload.begin() + 22, 0);
    check(!chast::parse_cursor_update(payload, got, &error), "incoming sprite requires a nonzero identity");

    got = update;
    chast::coalesce_cursor_update(got, moved);
    check(got.x == moved.x && got.sprite == update.sprite,
          "coalesced pointer motion retains an unread sprite");
    moved.visible = false;
    chast::coalesce_cursor_update(got, moved);
    check(!got.visible && got.sprite == update.sprite, "hide preserves the unread matching shape");
    moved.shape_id++;
    chast::coalesce_cursor_update(got, moved);
    check(got.sprite.empty(), "a different shape cannot inherit the old sprite");
    got = update;
    moved = update; moved.sprite.clear(); moved.width++;
    chast::coalesce_cursor_update(got, moved);
    check(got.sprite.empty(), "changed geometry cannot inherit the old sprite");
}

void test_cursor_shape_request() {
    std::string error;
    chast::CursorShapeRequest request;
    check(request.stream_id == chast::kCursorCurrentStream && request.shape_id == 0,
          "CursorShapeRequest defaults to the current stream and shape");
    const std::vector<uint8_t> message = chast::make_cursor_shape_request(request);
    check(message.size() == chast::kControlHeaderSize + 16 &&
              message[6] == static_cast<uint8_t>(chast::ControlType::CursorShapeRequest),
          "CursorShapeRequest has a fixed payload and names its control type");
    chast::CursorShapeRequest got;
    check(chast::parse_cursor_shape_request(payload_of(message), got, &error) &&
              got.stream_id == chast::kCursorCurrentStream && got.shape_id == 0,
          "CursorShapeRequest round-trips the current-stream sentinel");
    request.stream_id = 0;
    request.shape_id = 0x1122334455667788ull;
    const auto explicit_payload = payload_of(chast::make_cursor_shape_request(request));
    check(chast::parse_cursor_shape_request(explicit_payload, got, &error) &&
              got.stream_id == 0 && got.shape_id == request.shape_id,
          "CursorShapeRequest round-trips an explicit stream and shape");
    auto reserved = explicit_payload;
    reserved[4] = 1;
    check(!chast::parse_cursor_shape_request(reserved, got, &error),
          "CursorShapeRequest with non-zero reserved bytes is rejected");
    bool truncations_rejected = true;
    for (size_t length = 0; length < explicit_payload.size(); ++length)
        truncations_rejected &= !chast::parse_cursor_shape_request(
            {explicit_payload.begin(), explicit_payload.begin() + length}, got, &error);
    check(truncations_rejected, "CursorShapeRequest rejects every truncated message");
    auto trailing = explicit_payload;
    trailing.push_back(0);
    check(!chast::parse_cursor_shape_request(trailing, got, &error),
          "CursorShapeRequest rejects trailing bytes");
}

void test_stream_info() {
    chast::ServerInfo sent;
    sent.codec = chast::VideoCodec::H264;
    sent.width = 1280;
    sent.height = 720;
    sent.source_width = 2560;
    sent.source_height = 1440;
    sent.framerate = 30;
    sent.bitrate = 4000000;
    sent.origin_x = 1920;
    sent.encoder = "mfxhw64 (VDENC AVC)";
    chast::DisplayDescription display;
    display.name = "\\\\.\\DISPLAY2";
    display.left = 1920;
    display.right = 3200;
    display.bottom = 720;
    sent.displays = {display};
    sent.audio.enabled = true;
    sent.audio.bitrate = 160000;
    sent.audio.extradata = {0x11, 0x90};

    const std::vector<uint8_t> hello_ack = chast::make_hello_ack(sent);
    const std::vector<uint8_t> stream_info = chast::make_stream_info(sent);
    check(payload_of(hello_ack) == payload_of(stream_info),
          "StreamInfo carries the HelloAck payload");
    check(stream_info.size() >= chast::kControlHeaderSize &&
              stream_info[6] == static_cast<uint8_t>(chast::ControlType::StreamInfo),
          "StreamInfo names its control type");

    chast::ServerInfo got;
    std::string error;
    const bool parsed = chast::parse_hello_ack(payload_of(stream_info), got, &error);
    check(parsed, "StreamInfo parses with the HelloAck parser");
    if (parsed) {
        check(got.width == sent.width && got.height == sent.height && got.codec == sent.codec,
              "StreamInfo carries the new stream parameters");
        check(got.source_width == 2560 && got.source_height == 1440,
              "StreamInfo keeps the source size while the encoded picture is scaled");
        check(got.origin_x == sent.origin_x && got.displays.size() == 1 &&
                  got.displays[0].left == 1920,
              "StreamInfo carries the new origin and display list");
        check(got.audio.enabled && got.audio.extradata == sent.audio.extradata,
              "StreamInfo carries the audio description");
    }

    sent.audio.enabled = false;
    sent.audio.extradata.clear();
    chast::ServerInfo muted;
    check(chast::parse_hello_ack(payload_of(chast::make_stream_info(sent)), muted, &error) &&
              !muted.audio.enabled,
          "StreamInfo can turn audio off mid-session");
}

void test_identity() {
    const std::string hex = "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF";
    check(chast::normalize_fingerprint(hex) == hex, "a canonical fingerprint is unchanged");
    check(chast::normalize_fingerprint("01:23:45:67:89:ab:cd:ef"
                                        "01:23:45:67:89:ab:cd:ef"
                                        "01:23:45:67:89:ab:cd:ef"
                                        "01:23:45:67:89:ab:cd:ef") == hex,
          "colons, lower case and spacing normalize to upper hex");
    check(chast::normalize_fingerprint(" 0123 4567 89ab cdef 0123 4567 89ab cdef"
                                       " 0123 4567 89ab cdef 0123 4567 89ab cdef ") == hex,
          "spaces between byte groups are accepted");
    check(chast::normalize_fingerprint(std::string(63, 'A')).empty(),
          "a 63-digit fingerprint is rejected");
    check(chast::normalize_fingerprint(std::string(65, 'A')).empty(),
          "a 65-digit fingerprint is rejected");
    check(chast::normalize_fingerprint(std::string(64, 'G')).empty(),
          "a non-hex fingerprint is rejected");
    check(chast::normalize_fingerprint("").empty(), "an empty fingerprint is rejected");

    check(chast::format_fingerprint(hex) ==
              "01:23:45:67:89:AB:CD:EF:01:23:45:67:89:AB:CD:EF:"
              "01:23:45:67:89:AB:CD:EF:01:23:45:67:89:AB:CD:EF",
          "formatting inserts a colon between bytes");
    check(chast::format_fingerprint("").empty(), "an empty fingerprint formats to nothing");

    check(chast::fingerprint_matches(hex, hex), "an identical fingerprint matches");
    check(chast::fingerprint_matches(chast::format_fingerprint(hex), hex),
          "a formatted pin matches the bare fingerprint");
    std::string other = hex;
    other.back() = '0';
    check(!chast::fingerprint_matches(other, hex), "a 1-bit difference is not a match");
    check(!chast::fingerprint_matches("not-a-fingerprint", hex),
          "an invalid pin never matches");
}

void test_input_events() {
    std::string error;

    chast::InputEvent mouse;
    mouse.kind = chast::InputKind::Mouse;
    mouse.mouse.action = chast::MouseAction::ButtonDown;
    mouse.mouse.buttons = chast::kMouseBack;
    mouse.mouse.x = -32768;
    mouse.mouse.y = 65535;
    mouse.modifiers = chast::kModifierLeftCtrl | chast::kModifierRightShift | chast::kLockCaps |
                      chast::kLockScroll;
    chast::InputEvent got;
    check(chast::parse_input_event(payload_of(chast::make_input_event(mouse)), got, &error),
          "mouse event round-trips");
    check(got.kind == chast::InputKind::Mouse && got.mouse.action == chast::MouseAction::ButtonDown,
          "mouse event keeps kind and action");
    check(got.mouse.buttons == chast::kMouseBack, "mouse event keeps the button");
    check(got.mouse.x == mouse.mouse.x && got.mouse.y == mouse.mouse.y,
          "mouse event keeps signed coordinates");
    check(got.modifiers == mouse.modifiers, "mouse event keeps the modifier and lock state");

    chast::InputEvent key;
    key.kind = chast::InputKind::Key;
    key.key.action = chast::KeyAction::Up;
    key.key.hid_usage = 0xE6;
    key.modifiers = chast::kModifierRightAlt;
    check(chast::parse_input_event(payload_of(chast::make_input_event(key)), got, &error),
          "key event round-trips");
    check(got.kind == chast::InputKind::Key && got.key.action == chast::KeyAction::Up,
          "key event keeps kind and action");
    check(got.key.hid_usage == 0xE6, "key event keeps the HID usage");
    check(got.modifiers == chast::kModifierRightAlt, "key event keeps the modifier bitmap");

    chast::InputEvent legacy;
    legacy.kind = chast::InputKind::LegacyKey;
    legacy.legacy_key.action = chast::KeyAction::Down;
    legacy.legacy_key.virtual_key = VK_RMENU;
    legacy.modifiers = chast::kModifierRightAlt;
    check(chast::parse_input_event(payload_of(chast::make_input_event(legacy)), got, &error),
          "legacy key event round-trips");
    check(got.kind == chast::InputKind::LegacyKey &&
              got.legacy_key.action == chast::KeyAction::Down,
          "legacy key event keeps kind and action");
    check(got.legacy_key.virtual_key == VK_RMENU, "legacy key event keeps the virtual key");
    check(got.modifiers == chast::kModifierRightAlt,
          "legacy key event keeps the modifier bitmap");

    chast::InputEvent touch;
    touch.kind = chast::InputKind::Touch;
    touch.touch.action = chast::TouchAction::Move;
    touch.touch.contact = chast::kMaxTouchContacts - 1;
    touch.touch.x = -1920;
    touch.touch.y = 1080;
    touch.touch.pressure = 777;
    touch.modifiers = chast::kModifierLeftShift;
    check(chast::parse_input_event(payload_of(chast::make_input_event(touch)), got, &error),
          "touch event round-trips");
    check(got.kind == chast::InputKind::Touch &&
              got.touch.action == chast::TouchAction::Move &&
              got.touch.contact == chast::kMaxTouchContacts - 1,
          "touch event keeps kind, action and contact");
    check(got.touch.x == -1920 && got.touch.y == 1080 && got.touch.pressure == 777,
          "touch event keeps signed coordinates and pressure");
    check(got.modifiers == chast::kModifierLeftShift, "touch event keeps the input state");

    chast::InputEvent pen;
    pen.kind = chast::InputKind::Pen;
    pen.pen.action = chast::TouchAction::Down;
    pen.pen.x = 100;
    pen.pen.y = -200;
    pen.pen.pressure = 900;
    pen.pen.flags = chast::kPenBarrel | chast::kPenInverted | chast::kPenEraser;
    pen.pen.tilt_x = -45;
    pen.pen.tilt_y = 30;
    check(chast::parse_input_event(payload_of(chast::make_input_event(pen)), got, &error),
          "pen event round-trips");
    check(got.kind == chast::InputKind::Pen && got.pen.action == chast::TouchAction::Down,
          "pen event keeps kind and action");
    check(got.pen.x == 100 && got.pen.y == -200 && got.pen.pressure == 900,
          "pen event keeps signed coordinates and pressure");
    check(got.pen.flags == (chast::kPenBarrel | chast::kPenInverted | chast::kPenEraser),
          "pen event keeps its button flags");
    check(got.pen.tilt_x == -45 && got.pen.tilt_y == 30, "pen event keeps signed tilt");

    chast::InputEvent pan;
    pan.kind = chast::InputKind::Gesture;
    pan.gesture.action = chast::GestureAction::Pan;
    pan.gesture.x = -120;
    pan.gesture.y = 240;
    pan.modifiers = chast::kModifierLeftShift;
    check(chast::parse_input_event(payload_of(chast::make_input_event(pan)), got, &error),
          "pan gesture round-trips");
    check(got.kind == chast::InputKind::Gesture &&
              got.gesture.action == chast::GestureAction::Pan,
          "pan gesture keeps kind and action");
    check(got.gesture.x == -120 && got.gesture.y == 240,
          "pan gesture keeps both signed deltas");
    check(got.modifiers == chast::kModifierLeftShift, "pan gesture keeps the input state");

    chast::InputEvent zoom;
    zoom.kind = chast::InputKind::Gesture;
    zoom.gesture.action = chast::GestureAction::Zoom;
    zoom.gesture.y = -120;
    check(chast::parse_input_event(payload_of(chast::make_input_event(zoom)), got, &error),
          "zoom gesture round-trips");
    check(got.kind == chast::InputKind::Gesture &&
              got.gesture.action == chast::GestureAction::Zoom && got.gesture.x == 0 &&
              got.gesture.y == -120,
          "zoom gesture keeps a vertical-only delta");

    auto rejects = [&](std::vector<uint8_t> payload, const char* what) {
        chast::InputEvent dropped;
        check(!chast::parse_input_event(payload, dropped, &error), what);
    };
    rejects(std::vector<uint8_t>(8), "short InputEvent is rejected");

    const std::vector<uint8_t> body = payload_of(chast::make_input_event(mouse));
    std::vector<uint8_t> unknown_kind = body;
    unknown_kind[0] = 9;
    rejects(unknown_kind, "unknown input kind is rejected");
    std::vector<uint8_t> unknown_action = body;
    unknown_action[1] = 9;
    rejects(unknown_action, "unknown mouse action is rejected");
    std::vector<uint8_t> unknown_buttons = body;
    unknown_buttons[2] = 0x80;
    rejects(unknown_buttons, "unknown mouse buttons are rejected");
    std::vector<uint8_t> no_usage = body;
    no_usage[0] = static_cast<uint8_t>(chast::InputKind::Key);
    rejects(no_usage, "key event without a HID usage is rejected");
    const std::vector<uint8_t> legacy_body = payload_of(chast::make_input_event(legacy));
    std::vector<uint8_t> no_virtual_key = legacy_body;
    no_virtual_key[12] = 0;
    no_virtual_key[13] = 0;
    rejects(no_virtual_key, "legacy key event without a virtual key is rejected");
    std::vector<uint8_t> wide_virtual_key = legacy_body;
    wide_virtual_key[12] = 0x01;
    wide_virtual_key[13] = 0x01;  // 257
    rejects(wide_virtual_key, "legacy key event above the virtual-key range is rejected");
    std::vector<uint8_t> legacy_action = legacy_body;
    legacy_action[1] = 2;
    rejects(legacy_action, "unknown legacy key action is rejected");
    std::vector<uint8_t> legacy_buttons = legacy_body;
    legacy_buttons[2] = 1;
    rejects(legacy_buttons, "legacy key event with mouse buttons is rejected");
    std::vector<uint8_t> unknown_modifiers = body;
    unknown_modifiers[15] = 0x80;
    rejects(unknown_modifiers, "unknown input state bits are rejected");
    std::vector<uint8_t> trailing_event = body;
    trailing_event.push_back(0);
    rejects(trailing_event, "InputEvent with trailing bytes is rejected");

    const std::vector<uint8_t> touch_body = payload_of(chast::make_input_event(touch));
    std::vector<uint8_t> touch_contact = touch_body;
    touch_contact[18] = chast::kMaxTouchContacts;
    rejects(touch_contact, "touch contact outside the slot range is rejected");
    std::vector<uint8_t> touch_action = touch_body;
    touch_action[1] = 9;
    rejects(touch_action, "unknown touch action is rejected");
    std::vector<uint8_t> touch_pressure = touch_body;
    touch_pressure[16] = 0x01;
    touch_pressure[17] = 0x04;  // 1025
    rejects(touch_pressure, "touch pressure above 1024 is rejected");
    std::vector<uint8_t> touch_tilt = touch_body;
    touch_tilt[20] = 1;
    rejects(touch_tilt, "touch event with pen tilt is rejected");

    const std::vector<uint8_t> pen_body = payload_of(chast::make_input_event(pen));
    std::vector<uint8_t> pen_flags = pen_body;
    pen_flags[19] = 0x08;
    rejects(pen_flags, "unknown pen flags are rejected");
    std::vector<uint8_t> pen_tilt = pen_body;
    pen_tilt[20] = 91;
    pen_tilt[21] = 0;
    rejects(pen_tilt, "pen tilt outside -90..90 is rejected");
    std::vector<uint8_t> pen_contact = pen_body;
    pen_contact[18] = 1;
    rejects(pen_contact, "pen event carrying a touch contact is rejected");

    std::vector<uint8_t> mouse_pressure = body;
    mouse_pressure[16] = 1;
    rejects(mouse_pressure, "mouse event carrying touch fields is rejected");
    std::vector<uint8_t> key_buttons = payload_of(chast::make_input_event(key));
    key_buttons[2] = 1;
    rejects(key_buttons, "key event carrying mouse buttons is rejected");

    const std::vector<uint8_t> pan_body = payload_of(chast::make_input_event(pan));
    std::vector<uint8_t> pan_action = pan_body;
    pan_action[1] = 2;
    rejects(pan_action, "unknown gesture action is rejected");
    std::vector<uint8_t> empty_gesture = pan_body;
    empty_gesture[4] = empty_gesture[5] = empty_gesture[6] = empty_gesture[7] = 0;
    empty_gesture[8] = empty_gesture[9] = empty_gesture[10] = empty_gesture[11] = 0;
    rejects(empty_gesture, "gesture without a delta is rejected");
    std::vector<uint8_t> pan_too_far = pan_body;
    pan_too_far[4] = static_cast<uint8_t>(chast::kMaxGestureDelta + 1);
    pan_too_far[5] = static_cast<uint8_t>((chast::kMaxGestureDelta + 1) >> 8);
    pan_too_far[6] = 0;
    pan_too_far[7] = 0;
    rejects(pan_too_far, "gesture delta past the limit is rejected");
    const std::vector<uint8_t> zoom_body = payload_of(chast::make_input_event(zoom));
    std::vector<uint8_t> zoom_horizontal = zoom_body;
    zoom_horizontal[4] = 120;
    rejects(zoom_horizontal, "zoom gesture with a horizontal delta is rejected");
    std::vector<uint8_t> gesture_buttons = pan_body;
    gesture_buttons[2] = 1;
    rejects(gesture_buttons, "gesture carrying mouse buttons is rejected");
    std::vector<uint8_t> gesture_pressure = pan_body;
    gesture_pressure[16] = 1;
    rejects(gesture_pressure, "gesture carrying touch pressure is rejected");

    chast::ClientStats stats;
    stats.received = 10;
    stats.decoded = 9;
    stats.crc_errors = 1;
    stats.decode_errors = 2;
    stats.digest = 0x0123456789ABCDEFull;
    stats.elapsed_ms = 3000;
    std::vector<uint8_t> stats_payload = payload_of(chast::make_stats(stats));
    chast::ClientStats got_stats;
    check(chast::parse_stats(stats_payload, got_stats, &error) &&
              got_stats.received == 10 && got_stats.decoded == 9 &&
              got_stats.crc_errors == 1 && got_stats.decode_errors == 2 &&
              got_stats.digest == stats.digest && got_stats.elapsed_ms == 3000,
          "Stats round-trips its counters");
    stats_payload.push_back(0);
    check(!chast::parse_stats(stats_payload, got_stats, &error),
          "Stats with trailing bytes is rejected");
}

// The injector's whole path except SendInput itself, which is what the dry
// run exists for: a test must not move the real pointer.
void test_injector_dry_run() {
    std::string error;
    struct InjectorFixture {
        std::unique_ptr<chast::InputInjector> injector;
    };

    auto key = [](uint16_t usage, chast::KeyAction action, uint16_t modifiers) {
        chast::InputEvent event;
        event.kind = chast::InputKind::Key;
        event.key.hid_usage = usage;
        event.key.action = action;
        event.modifiers = modifiers;
        return event;
    };

    // A coherent chord needs exactly one injection per event.
    {
        InjectorFixture fixture{chast::InputInjector::create(true, &error)};
        check(fixture.injector != nullptr, "the dry-run injector starts");
        if (fixture.injector) {
            chast::InputEvent move;
            move.kind = chast::InputKind::Mouse;
            move.mouse.action = chast::MouseAction::Move;
            move.mouse.x = 40;
            move.mouse.y = 20;
            move.modifiers = chast::kModifierLeftShift;
            fixture.injector->submit(key(0xE1, chast::KeyAction::Down,
                                         chast::kModifierLeftShift));
            fixture.injector->submit(move);
            fixture.injector->submit(key(0x04, chast::KeyAction::Down,
                                         chast::kModifierLeftShift));
            fixture.injector->submit(key(0x04, chast::KeyAction::Up,
                                         chast::kModifierLeftShift));
            fixture.injector->submit(key(0xE1, chast::KeyAction::Up, 0));

            fixture.injector->stop();
            const chast::InputStats stats = fixture.injector->stats();
            check(stats.applied == 5, "a coherent chord is injected once per event");
            check(stats.rejected == 0 && stats.failed == 0 && stats.dropped == 0,
                  "a coherent chord has no rejects, failures or drops");
        }
    }

    // A Shift Down that never arrived is synthesized from the next bitmap.
    {
        InjectorFixture fixture{chast::InputInjector::create(true, &error)};
        if (fixture.injector) {
            fixture.injector->submit(key(0x04, chast::KeyAction::Down,
                                         chast::kModifierLeftShift));
            fixture.injector->submit(key(0x04, chast::KeyAction::Up,
                                         chast::kModifierLeftShift));
            fixture.injector->stop();  // lifts the synthesized Shift
            const chast::InputStats stats = fixture.injector->stats();
            check(stats.applied == 4, "a missing modifier press is synthesized once");
        }
    }

    // A Shift Up that never arrived is lifted by the next empty bitmap.
    {
        InjectorFixture fixture{chast::InputInjector::create(true, &error)};
        if (fixture.injector) {
            fixture.injector->submit(key(0xE1, chast::KeyAction::Down,
                                         chast::kModifierLeftShift));
            fixture.injector->submit(key(0x04, chast::KeyAction::Down, 0));
            fixture.injector->submit(key(0x04, chast::KeyAction::Up, 0));
            fixture.injector->stop();  // nothing is left held
            const chast::InputStats stats = fixture.injector->stats();
            check(stats.applied == 4, "a missing modifier release is repaired once");
        }
    }

    // Synthetic AltGr Ctrl is removed by the native viewer; a real Ctrl plus
    // RightAlt must reach the host unchanged.
    {
        InjectorFixture fixture{chast::InputInjector::create(true, &error)};
        if (fixture.injector) {
            const uint16_t altgr = chast::kModifierLeftCtrl | chast::kModifierRightAlt;
            fixture.injector->submit(key(0xE0, chast::KeyAction::Down,
                                         chast::kModifierLeftCtrl));
            fixture.injector->submit(key(0xE6, chast::KeyAction::Down, altgr));
            fixture.injector->submit(key(0xE6, chast::KeyAction::Up,
                                         chast::kModifierLeftCtrl));
            fixture.injector->submit(key(0xE0, chast::KeyAction::Up, 0));
            fixture.injector->stop();
            const chast::InputStats stats = fixture.injector->stats();
            check(stats.applied == 4, "real Ctrl+RightAlt injects four transitions");
            check(stats.rejected == 0 && stats.failed == 0 && stats.dropped == 0,
                  "Ctrl+RightAlt has no rejects, failures or drops");
        }
    }

    // Lock state is borrowed for each affected event, then restored so a
    // remote session does not change the host's own typing state.
    {
        InjectorFixture fixture{chast::InputInjector::create(true, &error)};
        if (fixture.injector) {
            fixture.injector->submit(key(0x04, chast::KeyAction::Down, chast::kLockCaps));
            fixture.injector->submit(key(0x04, chast::KeyAction::Up, chast::kLockCaps));
            fixture.injector->submit(key(0x04, chast::KeyAction::Down, 0));
            fixture.injector->submit(key(0x04, chast::KeyAction::Up, 0));
            fixture.injector->stop();
            const chast::InputStats stats = fixture.injector->stats();
            check(stats.lock_toggles == 4, "Caps is adjusted and restored for both events");
            check(stats.applied == 12, "four lock taps plus four original events");
            check(stats.rejected == 0 && stats.failed == 0,
                  "lock synchronization injects cleanly");
        }
    }

    // A host already in the reported lock state is left alone.
    {
        InjectorFixture fixture{chast::InputInjector::create(true, &error)};
        if (fixture.injector) {
            fixture.injector->submit(key(0xE0, chast::KeyAction::Down, 0));
            fixture.injector->stop();
            check(fixture.injector->stats().lock_toggles == 0,
                  "an already matching lock state is left alone");
        }
    }

    for (const uint16_t usage : {uint16_t{0x39}, uint16_t{0x53}, uint16_t{0x47}}) {
        auto injector = chast::InputInjector::create(true, &error);
        if (!injector) continue;
        injector->submit(key(usage, chast::KeyAction::Down, chast::kLockStateMask));
        injector->submit(key(usage, chast::KeyAction::Up, chast::kLockStateMask));
        injector->stop();
        check(injector->stats().applied == 2 && injector->stats().lock_toggles == 0,
              "a physical lock key is never synchronized with itself");
    }
    {
        auto injector = chast::InputInjector::create(true, &error);
        if (injector) {
            for (int i = 0; i < 5; ++i) injector->submit(key(0x04, chast::KeyAction::Down, 0));
            injector->submit(key(0x04, chast::KeyAction::Up, 0));
            injector->submit(key(0x48, chast::KeyAction::Down, 0));
            injector->stop();
            check(injector->stats().applied == 8 && injector->stats().rejected == 0,
                  "repeats inject every down and Pause is released on teardown");
        }
    }

    // A pinch becomes one Ctrl+wheel chord and leaves no Ctrl behind: the
    // trailing release is part of the three injections, not a stop() extra.
    {
        InjectorFixture fixture{chast::InputInjector::create(true, &error)};
        if (fixture.injector) {
            chast::InputEvent gesture;
            gesture.kind = chast::InputKind::Gesture;
            gesture.gesture.action = chast::GestureAction::Zoom;
            gesture.gesture.y = 240;
            fixture.injector->submit(gesture);
            fixture.injector->stop();
            const chast::InputStats stats = fixture.injector->stats();
            check(stats.applied == 3 && stats.rejected == 0 && stats.failed == 0,
                  "a pinch is a Ctrl press, one wheel step and a Ctrl release");
        }
    }

    // A two-finger pan is two wheel steps on the axes it moved.
    {
        InjectorFixture fixture{chast::InputInjector::create(true, &error)};
        if (fixture.injector) {
            chast::InputEvent gesture;
            gesture.kind = chast::InputKind::Gesture;
            gesture.gesture.action = chast::GestureAction::Pan;
            gesture.gesture.x = -120;
            gesture.gesture.y = 240;
            fixture.injector->submit(gesture);
            fixture.injector->stop();
            const chast::InputStats stats = fixture.injector->stats();
            check(stats.applied == 2 && stats.rejected == 0 && stats.failed == 0,
                  "a pan is one horizontal and one vertical wheel step");
        }
    }

    // InputRelease lifts what is held, in order, without stopping the thread.
    {
        InjectorFixture fixture{chast::InputInjector::create(true, &error)};
        if (fixture.injector) {
            fixture.injector->submit(key(0xE0, chast::KeyAction::Down,
                                         chast::kModifierLeftCtrl));
            fixture.injector->release_held();
            auto applied = [&] { return fixture.injector->stats().applied; };
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (applied() < 2 && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            check(applied() == 2, "a release request lifts the held modifier");
        }
    }

    // Fast toggling of a held modifier stays balanced.
    {
        InjectorFixture fixture{chast::InputInjector::create(true, &error)};
        if (fixture.injector) {
            for (int i = 0; i < 10; ++i) {
                fixture.injector->submit(key(0xE1, chast::KeyAction::Down,
                                             chast::kModifierLeftShift));
                fixture.injector->submit(key(0xE1, chast::KeyAction::Up, 0));
            }
            fixture.injector->stop();
            const chast::InputStats stats = fixture.injector->stats();
            check(stats.applied == 20, "rapid modifier toggling injects every transition once");
        }
    }

    // Composed text is typed as Unicode, so the host layout does not matter.
    // CRLF produces one Return, a surrogate pair is one character, and a block
    // that fails valid_text_input() is rejected instead of queued.
    {
        InjectorFixture fixture{chast::InputInjector::create(true, &error)};
        if (fixture.injector) {
            fixture.injector->submit_text("A中\n");
            fixture.injector->submit_text("😀\r\n");
            fixture.injector->submit_text("");
            fixture.injector->submit_text(std::string("a\0b", 3));
            fixture.injector->submit_text(std::string(chast::kMaxTextInputBytes + 1, 'a'));
            fixture.injector->stop();
            const chast::InputStats stats = fixture.injector->stats();
            check(stats.applied == 5,
                  "text input counts one injection per code point and newline");
            check(stats.rejected == 3, "empty, NUL and oversized text are rejected");
            check(stats.failed == 0 && stats.dropped == 0,
                  "composed text injects cleanly");
        }
    }

    InjectorFixture fixture{chast::InputInjector::create(true, &error)};
    if (!fixture.injector) {
        return;
    }
    chast::InputEvent held;
    held.kind = chast::InputKind::Key;
    held.key.hid_usage = 0xE0;  // Left Ctrl, never released by the peer
    fixture.injector->submit(held);

    chast::InputEvent unknown;
    unknown.kind = chast::InputKind::Key;
    unknown.key.hid_usage = 0xFFFF;
    fixture.injector->submit(unknown);

    fixture.injector->stop();
    const chast::InputStats stats = fixture.injector->stats();
    check(stats.applied == 2, "stop() releases the key left down and counts it");
    check(stats.rejected == 1, "an unmappable HID usage is rejected");
}

void test_scancodes() {
    uint16_t scan = 0;
    bool extended = false;

    check(chast::hid_to_scancode(0x04, scan, extended) && scan == 0x1E && !extended,
          "HID A maps to set 1 0x1E");
    check(chast::hid_to_scancode(0x28, scan, extended) && scan == 0x1C && !extended,
          "HID Enter maps to set 1 0x1C");
    check(chast::hid_to_scancode(0x50, scan, extended) && scan == 0x4B && extended,
          "HID Left arrow maps to the extended 0x4B");
    check(chast::hid_to_scancode(0xE5, scan, extended) && scan == 0x36 && !extended,
          "HID Right Shift maps to 0x36");
    check(chast::hid_to_scancode(0xE6, scan, extended) && scan == 0x38 && extended,
          "HID Right Alt maps to the extended 0x38");
    check(chast::hid_to_scancode(0x58, scan, extended) && scan == 0x1C && extended,
          "HID keypad Enter maps to the extended 0x1C");
    check(!chast::hid_to_scancode(0x48, scan, extended), "HID Pause is rejected (needs E1)");
    check(!chast::hid_to_scancode(0x00, scan, extended), "unused HID id is rejected");
}

// Real SendInput, only when asked for on the command line: moves the pointer
// to a known virtual-desktop coordinate, reads it back, and puts it where it
// was. No clicks and no keys, so nothing on the desktop reacts.
bool test_live_pointer() {
    POINT saved{};
    if (!GetCursorPos(&saved)) {
        check(false, "live: cannot read the current pointer position");
        return false;
    }
    const int32_t left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int32_t top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int32_t width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int32_t height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (width <= 0 || height <= 0) {
        check(false, "live: no virtual screen metrics");
        return false;
    }

    struct Restore {
        POINT point;
        ~Restore() {
            SetCursorPos(point.x, point.y);
        }
    } restore{saved};

    std::string error;
    std::unique_ptr<chast::InputInjector> injector =
        chast::InputInjector::create(false, &error);
    if (!injector) {
        check(false, "live: the injector starts");
        return false;
    }

    // Aim at 3/4 across and 1/2 down, then read the result back.
    const int32_t target_x = left + width * 3 / 4;
    const int32_t target_y = top + height / 2;
    chast::InputEvent move;
    move.kind = chast::InputKind::Mouse;
    move.mouse.action = chast::MouseAction::Move;
    move.mouse.x = target_x;
    move.mouse.y = target_y;
    injector->submit(move);

    POINT reached{};
    bool landed = false;
    for (int attempt = 0; attempt < 50 && !landed; ++attempt) {
        Sleep(10);
        if (!GetCursorPos(&reached)) {
            break;
        }
        // Absolute injection quantizes to 1/65535 of the virtual screen, so a
        // pixel or two of error is expected, not a failure.
        landed = std::abs(reached.x - target_x) <= 2 && std::abs(reached.y - target_y) <= 2;
    }
    std::printf("     target=(%d,%d) reached=(%d,%d)\n", target_x, target_y, reached.x,
                reached.y);
    check(landed, "live: an absolute move lands on the requested pixel");

    injector->stop();
    const chast::InputStats stats = injector->stats();
    check(stats.applied == 1 && stats.failed == 0, "live: SendInput accepted the move");
    return landed;
}

void test_file_transfer() {
    std::string error;
    chast::FileOffer offer;
    offer.transfer_id = 7;
    offer.size = 12;
    offer.resume = true;
    offer.name = "report-\xE6\x8A\xA5\xE5\x91\x8A.pdf";
    offer.relative_path = "reports/2026";
    offer.sha256.fill(0xAB);
    offer.modified_time = 1762999999;

    chast::FileOffer got_offer;
    check(chast::parse_file_offer(payload_of(chast::make_file_offer(offer)), got_offer,
                                  &error) &&
              got_offer.transfer_id == 7 && got_offer.size == 12 && got_offer.resume &&
              !got_offer.clipboard && !got_offer.directory && got_offer.name == offer.name &&
              got_offer.sha256 == offer.sha256 &&
              got_offer.relative_path == offer.relative_path &&
              got_offer.modified_time == 1762999999,
          "FileOffer round-trips id, size, resume flag, digest, UTF-8 name, directory and time");

    chast::FileOffer clipboard_offer = offer;
    clipboard_offer.clipboard = true;
    chast::FileOffer got_clipboard;
    check(chast::parse_file_offer(payload_of(chast::make_file_offer(clipboard_offer)),
                                  got_clipboard, &error) &&
              got_clipboard.resume && got_clipboard.clipboard &&
              got_clipboard.name == offer.name &&
              got_clipboard.relative_path == offer.relative_path,
          "the v34 clipboard flag rides beside the resume flag");

    chast::FileOffer directory_offer;
    directory_offer.transfer_id = 8;
    directory_offer.name = "empty";
    directory_offer.relative_path = "Trip/2026";
    directory_offer.directory = true;
    chast::FileOffer got_directory;
    check(chast::parse_file_offer(payload_of(chast::make_file_offer(directory_offer)),
                                  got_directory, &error) &&
              got_directory.transfer_id == 8 && got_directory.directory &&
              got_directory.size == 0 && !got_directory.resume &&
              !got_directory.clipboard && got_directory.name == "empty" &&
              got_directory.relative_path == "Trip/2026" &&
              got_directory.modified_time == 0,
          "FileOffer round-trips a directory with its parent path");

    auto directory_payload = [&] {
        return payload_of(chast::make_file_offer(directory_offer));
    };
    chast::FileOffer bad_directory = directory_offer;
    bad_directory.clipboard = true;
    check(chast::make_file_offer(bad_directory).empty(),
          "the maker refuses a clipboard directory FileOffer");
    bad_directory = directory_offer;
    bad_directory.resume = true;
    check(chast::make_file_offer(bad_directory).empty(),
          "the maker refuses a resumable directory FileOffer");
    bad_directory = directory_offer;
    bad_directory.size = 1;
    check(chast::make_file_offer(bad_directory).empty(),
          "the maker refuses a non-empty directory FileOffer");
    bad_directory = directory_offer;
    bad_directory.modified_time = 1;
    check(chast::make_file_offer(bad_directory).empty(),
          "the maker refuses a directory FileOffer with a modification time");
    bad_directory = directory_offer;
    bad_directory.sha256[0] = 1;
    check(chast::make_file_offer(bad_directory).empty(),
          "the maker refuses a directory FileOffer with a digest");

    chast::FileOffer legacy_offer = offer;
    legacy_offer.relative_path.clear();
    std::vector<uint8_t> legacy = payload_of(chast::make_file_offer(legacy_offer));
    legacy.resize(legacy.size() - 8);  // drop the v69 modification time
    chast::FileOffer got_legacy;
    check(chast::parse_file_offer(legacy, got_legacy, &error) &&
              got_legacy.name == offer.name && got_legacy.relative_path.empty() &&
              got_legacy.modified_time == 0,
          "a v22 FileOffer without the modification time still parses at the root");
    legacy.resize(legacy.size() - 2);  // also drop the empty v22 directory field
    check(chast::parse_file_offer(legacy, got_legacy, &error) &&
              got_legacy.name == offer.name && got_legacy.relative_path.empty(),
          "a v21 FileOffer without the directory field parses at the receive root");

    check(chast::make_offer_relative_path("Trip", "2024\\07") == "Trip/2024/07" &&
              chast::make_offer_relative_path("Trip", "2024/07") == "Trip/2024/07" &&
              chast::make_offer_relative_path("Trip", ".") == "Trip" &&
              chast::make_offer_relative_path("Trip", "") == "Trip" &&
              chast::make_offer_relative_path("Trip", "\\2024") == "Trip/2024",
          "upload directories convert native separators to '/' below the top folder");

    auto rejects_offer = [&](std::vector<uint8_t> payload, const char* what) {
        chast::FileOffer dropped;
        check(!chast::parse_file_offer(payload, dropped, &error), what);
    };
    auto rejects_relative = [&](const std::string& relative,
                                const char* maker_what, const char* parser_what) {
        chast::FileOffer bad = offer;
        bad.relative_path = relative;
        check(chast::make_file_offer(bad).empty(), maker_what);

        // The maker refuses the path, so replace the empty directory field in
        // an otherwise valid root offer to exercise the parser independently.
        chast::FileOffer rooted_offer = offer;
        rooted_offer.relative_path.clear();
        std::vector<uint8_t> payload = payload_of(chast::make_file_offer(rooted_offer));
        payload.resize(payload.size() - 8);  // append the directory in place of the time
        payload.push_back(static_cast<uint8_t>(relative.size() & 0xFF));
        payload.push_back(static_cast<uint8_t>((relative.size() >> 8) & 0xFF));
        payload.insert(payload.end(), relative.begin(), relative.end());
        rejects_offer(std::move(payload), parser_what);
    };
    rejects_relative("/absolute", "the maker refuses an absolute FileOffer directory",
                     "an absolute FileOffer directory is rejected");
    rejects_relative("C:/Windows", "the maker refuses a drive-letter FileOffer directory",
                     "a drive-letter FileOffer directory is rejected");
    rejects_relative("reports/../secret", "the maker refuses a FileOffer directory with ..",
                     "a FileOffer directory with .. is rejected");
    rejects_relative("reports/./2026", "the maker refuses a FileOffer directory with .",
                     "a FileOffer directory with . is rejected");
    rejects_relative("reports//2026",
                     "the maker refuses a FileOffer directory with an empty part",
                     "a FileOffer directory with an empty part is rejected");
    rejects_relative("reports\\2026", "the maker refuses a FileOffer directory with a backslash",
                     "a FileOffer directory with a backslash is rejected");
    // make_file_offer clears an over-long directory, so build the wire form by
    // hand to prove the parser rejects it rather than truncating.
    chast::FileOffer rooted = offer;
    rooted.relative_path.clear();
    std::vector<uint8_t> overlong = payload_of(chast::make_file_offer(rooted));
    overlong.resize(overlong.size() - 8);  // the appended directory replaces the v69 time
    const size_t overlong_length = chast::kMaxFileRelativePathBytes + 1;
    overlong.push_back(static_cast<uint8_t>(overlong_length & 0xFF));
    overlong.push_back(static_cast<uint8_t>((overlong_length >> 8) & 0xFF));
    overlong.insert(overlong.end(), overlong_length, 'a');
    rejects_offer(std::move(overlong), "an over-long FileOffer directory is rejected");
    std::string deep;
    for (size_t i = 0; i <= chast::kMaxFileRelativeComponents; ++i) {
        if (!deep.empty()) {
            deep.push_back('/');
        }
        deep.push_back('a');
    }
    rejects_relative(deep, "the maker refuses a too-deep FileOffer directory",
                     "a too-deep FileOffer directory is rejected");
    std::vector<uint8_t> unknown_flags = payload_of(chast::make_file_offer(offer));
    unknown_flags[12] = 0x08;  // id(4) + size(8), then flags
    rejects_offer(std::move(unknown_flags), "FileOffer with unknown flags is rejected");

    std::vector<uint8_t> directory_clipboard = directory_payload();
    directory_clipboard[12] = static_cast<uint8_t>(directory_clipboard[12] |
                                                    chast::kFileOfferFlagClipboard);
    rejects_offer(std::move(directory_clipboard),
                  "parsing rejects a clipboard directory FileOffer");
    std::vector<uint8_t> directory_resume = directory_payload();
    directory_resume[12] = static_cast<uint8_t>(directory_resume[12] |
                                                 chast::kFileOfferFlagResume);
    rejects_offer(std::move(directory_resume), "parsing rejects a resumable directory FileOffer");
    std::vector<uint8_t> directory_size = directory_payload();
    directory_size[4] = 1;
    rejects_offer(std::move(directory_size), "parsing rejects a non-empty directory FileOffer");
    std::vector<uint8_t> directory_time = directory_payload();
    directory_time.back() = 1;
    rejects_offer(std::move(directory_time),
                  "parsing rejects a directory FileOffer with a modification time");
    std::vector<uint8_t> directory_digest = directory_payload();
    directory_digest[13] = 1;
    rejects_offer(std::move(directory_digest),
                  "parsing rejects a directory FileOffer with a digest");

    std::vector<uint8_t> empty_name = payload_of(chast::make_file_offer(offer));
    // id(4) size(8) flags(1) digest(32), then the u16 name length.
    constexpr size_t kNameLengthAt = 45;
    empty_name[kNameLengthAt] = 0;
    empty_name[kNameLengthAt + 1] = 0;
    empty_name.resize(kNameLengthAt + 2);
    rejects_offer(std::move(empty_name), "FileOffer without a name is rejected");

    std::vector<uint8_t> long_name = payload_of(chast::make_file_offer(offer));
    long_name[kNameLengthAt] = static_cast<uint8_t>(chast::kMaxFileNameBytes + 1);
    long_name[kNameLengthAt + 1] =
        static_cast<uint8_t>((chast::kMaxFileNameBytes + 1) >> 8);
    rejects_offer(std::move(long_name), "FileOffer with an oversized name is rejected");

    std::vector<uint8_t> trailing = payload_of(chast::make_file_offer(offer));
    trailing.push_back(0x55);
    rejects_offer(std::move(trailing), "FileOffer with trailing bytes is rejected");

    chast::FileOffer huge;
    huge.transfer_id = 1;
    // The maker refuses a size past the limit (it returns an empty message),
    // so build a valid offer and raise the size field on the wire instead.
    huge.size = chast::kMaxFileTransferBytes;
    huge.name = "huge.bin";
    std::vector<uint8_t> huge_payload = payload_of(chast::make_file_offer(huge));
    const uint64_t over_limit = chast::kMaxFileTransferBytes + 1;
    for (size_t i = 0; i < 8; ++i) {
        // transfer id (4 bytes), then the little-endian size.
        huge_payload[4 + i] = static_cast<uint8_t>(over_limit >> (8 * i));
    }
    rejects_offer(std::move(huge_payload), "FileOffer past the protocol limit is rejected");

    chast::FileAnswer answer;
    answer.transfer_id = 7;
    answer.code = chast::FileCode::Ok;
    answer.resume_offset = 4096;
    chast::FileAnswer got_answer;
    check(chast::parse_file_answer(payload_of(chast::make_file_answer(answer)), got_answer,
                                   &error) &&
              got_answer.transfer_id == 7 && got_answer.code == chast::FileCode::Ok &&
              got_answer.resume_offset == 4096,
          "FileAnswer round-trips a resume offset");
    answer.code = chast::FileCode::Busy;
    answer.reason = "another transfer is active";
    check(chast::parse_file_answer(payload_of(chast::make_file_answer(answer)), got_answer,
                                   &error) &&
              got_answer.code == chast::FileCode::Busy &&
              got_answer.resume_offset == 0 &&
              got_answer.reason == answer.reason,
          "a refused FileAnswer carries its reason and no offset");

    std::vector<uint8_t> bad_answer_code =
        payload_of(chast::make_file_answer(answer));
    bad_answer_code[4] = 0xFF;  // id(4), then the code
    check(!chast::parse_file_answer(bad_answer_code, got_answer, &error),
          "FileAnswer with an unknown code is rejected");

    chast::FileResult result;
    result.transfer_id = 7;
    result.code = chast::FileCode::DigestMismatch;
    result.received = 12;
    result.reason = "sha-256 mismatch";
    chast::FileResult got_result;
    check(chast::parse_file_result(payload_of(chast::make_file_result(result)), got_result,
                                   &error) &&
              got_result.code == chast::FileCode::DigestMismatch &&
              got_result.received == 12 && got_result.reason == result.reason,
          "FileResult round-trips a digest mismatch");
    result.code = chast::FileCode::Busy;
    std::vector<uint8_t> result_busy = payload_of(chast::make_file_result(result));
    check(!chast::parse_file_result(result_busy, got_result, &error),
          "FileResult refuses a code it cannot report");

    chast::FileCancel cancel;
    cancel.transfer_id = 7;
    cancel.reason = "viewer cancelled";
    chast::FileCancel got_cancel;
    check(chast::parse_file_cancel(payload_of(chast::make_file_cancel(cancel)), got_cancel,
                                   &error) &&
              got_cancel.transfer_id == 7 && got_cancel.code == chast::FileCode::Cancelled &&
              got_cancel.reason == cancel.reason,
          "FileCancel round-trips");
    cancel.code = chast::FileCode::IoError;
    std::vector<uint8_t> cancel_io = payload_of(chast::make_file_cancel(cancel));
    check(!chast::parse_file_cancel(cancel_io, got_cancel, &error),
          "FileCancel with a non-cancel code is rejected");

    chast::FileOffer zero_offer = offer;
    zero_offer.transfer_id = 0;
    check(chast::make_file_offer(zero_offer).empty(),
          "the FileOffer maker refuses a zero transfer id");
    chast::FileOffer empty_named = offer;
    empty_named.name.clear();
    check(chast::make_file_offer(empty_named).empty(),
          "the FileOffer maker refuses an empty name");
    chast::FileOffer invalid_named = offer;
    invalid_named.name = "bad\xFFname";
    check(chast::make_file_offer(invalid_named).empty(),
          "the FileOffer maker refuses a non-UTF-8 name");

    std::vector<uint8_t> zero_offer_wire = payload_of(chast::make_file_offer(offer));
    std::fill(zero_offer_wire.begin(), zero_offer_wire.begin() + 4, 0);
    rejects_offer(std::move(zero_offer_wire), "FileOffer with a zero transfer id is rejected");

    chast::FileAnswer zero_answer;
    zero_answer.transfer_id = 0;
    zero_answer.code = chast::FileCode::Ok;
    check(chast::make_file_answer(zero_answer).empty(),
          "the FileAnswer maker refuses a zero transfer id");
    std::vector<uint8_t> zero_answer_wire =
        payload_of(chast::make_file_answer(answer));
    std::fill(zero_answer_wire.begin(), zero_answer_wire.begin() + 4, 0);
    check(!chast::parse_file_answer(zero_answer_wire, got_answer, &error),
          "FileAnswer with a zero transfer id is rejected");

    chast::FileResult zero_result;
    zero_result.transfer_id = 0;
    zero_result.code = chast::FileCode::Cancelled;
    check(chast::make_file_result(zero_result).empty(),
          "the FileResult maker refuses a zero transfer id");
    result.code = chast::FileCode::DigestMismatch;
    std::vector<uint8_t> zero_result_wire = payload_of(chast::make_file_result(result));
    std::fill(zero_result_wire.begin(), zero_result_wire.begin() + 4, 0);
    check(!chast::parse_file_result(zero_result_wire, got_result, &error),
          "FileResult with a zero transfer id is rejected");

    chast::FileCancel zero_cancel;
    zero_cancel.transfer_id = 0;
    check(chast::make_file_cancel(zero_cancel).empty(),
          "the FileCancel maker refuses a zero transfer id");
    cancel.code = chast::FileCode::Cancelled;
    std::vector<uint8_t> zero_cancel_wire = payload_of(chast::make_file_cancel(cancel));
    std::fill(zero_cancel_wire.begin(), zero_cancel_wire.begin() + 4, 0);
    check(!chast::parse_file_cancel(zero_cancel_wire, got_cancel, &error),
          "FileCancel with a zero transfer id is rejected");

    chast::FileConflict conflict;
    conflict.transfer_id = 7;
    conflict.identical = true;
    conflict.existing_size = 12;
    conflict.existing_modified_time = 1762999999;
    chast::FileConflict got_conflict;
    check(chast::parse_file_conflict(payload_of(chast::make_file_conflict(conflict)),
                                     got_conflict, &error) &&
              got_conflict.transfer_id == 7 && got_conflict.identical &&
              got_conflict.existing_size == 12 &&
              got_conflict.existing_modified_time == 1762999999,
          "FileConflict round-trips the identical flag and the existing file");
    std::vector<uint8_t> conflict_flags = payload_of(chast::make_file_conflict(conflict));
    conflict_flags[4] = 0x02;  // id(4), then the flags byte
    check(!chast::parse_file_conflict(conflict_flags, got_conflict, &error),
          "FileConflict with unknown flags is rejected");
    std::vector<uint8_t> conflict_reserved = payload_of(chast::make_file_conflict(conflict));
    conflict_reserved[5] = 1;  // first reserved byte
    check(!chast::parse_file_conflict(conflict_reserved, got_conflict, &error),
          "FileConflict with a nonzero reserved byte is rejected");
    std::vector<uint8_t> conflict_trailing = payload_of(chast::make_file_conflict(conflict));
    conflict_trailing.push_back(0x55);
    check(!chast::parse_file_conflict(conflict_trailing, got_conflict, &error),
          "FileConflict with trailing bytes is rejected");
    chast::FileConflict zero_conflict;
    check(chast::make_file_conflict(zero_conflict).empty(),
          "the FileConflict maker refuses a zero transfer id");
    std::vector<uint8_t> zero_conflict_wire = payload_of(chast::make_file_conflict(conflict));
    std::fill(zero_conflict_wire.begin(), zero_conflict_wire.begin() + 4, 0);
    check(!chast::parse_file_conflict(zero_conflict_wire, got_conflict, &error),
          "FileConflict with a zero transfer id is rejected");

    chast::FileConflictAnswer conflict_answer;
    conflict_answer.transfer_id = 7;
    conflict_answer.decision = chast::FileConflictDecision::Overwrite;
    chast::FileConflictAnswer got_conflict_answer;
    check(chast::parse_file_conflict_answer(
              payload_of(chast::make_file_conflict_answer(conflict_answer)),
              got_conflict_answer, &error) &&
              got_conflict_answer.transfer_id == 7 &&
              got_conflict_answer.decision == chast::FileConflictDecision::Overwrite,
          "FileConflictAnswer round-trips the overwrite decision");
    std::vector<uint8_t> bad_decision =
        payload_of(chast::make_file_conflict_answer(conflict_answer));
    bad_decision[4] = 3;  // id(4), then the decision byte
    check(!chast::parse_file_conflict_answer(bad_decision, got_conflict_answer, &error),
          "FileConflictAnswer with an unknown decision is rejected");
    std::vector<uint8_t> conflict_answer_reserved =
        payload_of(chast::make_file_conflict_answer(conflict_answer));
    conflict_answer_reserved[5] = 1;
    check(!chast::parse_file_conflict_answer(conflict_answer_reserved, got_conflict_answer,
                                             &error),
          "FileConflictAnswer with a nonzero reserved byte is rejected");
    std::vector<uint8_t> conflict_answer_trailing =
        payload_of(chast::make_file_conflict_answer(conflict_answer));
    conflict_answer_trailing.push_back(0x55);
    check(!chast::parse_file_conflict_answer(conflict_answer_trailing, got_conflict_answer,
                                             &error),
          "FileConflictAnswer with trailing bytes is rejected");
    chast::FileConflictAnswer zero_conflict_answer;
    check(chast::make_file_conflict_answer(zero_conflict_answer).empty(),
          "the FileConflictAnswer maker refuses a zero transfer id");
    std::vector<uint8_t> zero_conflict_answer_wire =
        payload_of(chast::make_file_conflict_answer(conflict_answer));
    std::fill(zero_conflict_answer_wire.begin(), zero_conflict_answer_wire.begin() + 4, 0);
    check(!chast::parse_file_conflict_answer(zero_conflict_answer_wire, got_conflict_answer,
                                             &error),
          "FileConflictAnswer with a zero transfer id is rejected");

    chast::FileStreamHeader header;
    header.transfer_id = 7;
    header.offset = 4096;
    uint8_t stream_header[chast::kFileStreamHeaderSize]{};
    chast::encode_file_stream_header(header, stream_header);
    chast::FileStreamHeader got_header;
    check(chast::decode_file_stream_header(stream_header, sizeof(stream_header), got_header,
                                           &error) &&
              got_header.transfer_id == 7 && got_header.offset == 4096 &&
              got_header.version == chast::kFileStreamVersion,
          "CFIL v1 header round-trips");
    uint8_t bad_magic[chast::kFileStreamHeaderSize]{};
    std::memcpy(bad_magic, stream_header, sizeof(bad_magic));
    bad_magic[0] = 'X';
    check(!chast::decode_file_stream_header(bad_magic, sizeof(bad_magic), got_header, &error),
          "CFIL header with bad magic is rejected");
    uint8_t bad_version[chast::kFileStreamHeaderSize]{};
    std::memcpy(bad_version, stream_header, sizeof(bad_version));
    bad_version[4] = 3;
    check(!chast::decode_file_stream_header(bad_version, sizeof(bad_version), got_header,
                                            &error),
          "CFIL header with a newer version is rejected");
    uint8_t bad_reserved[chast::kFileStreamHeaderSize]{};
    std::memcpy(bad_reserved, stream_header, sizeof(bad_reserved));
    bad_reserved[5] = 1;
    check(!chast::decode_file_stream_header(bad_reserved, sizeof(bad_reserved), got_header,
                                            &error),
          "CFIL header with reserved bytes is rejected");
    check(!chast::decode_file_stream_header(stream_header,
                                            chast::kFileStreamHeaderSize - 1, got_header,
                                            &error),
          "a truncated CFIL header is rejected");

    chast::FileStreamHeader compressed_header;
    compressed_header.transfer_id = 11;
    compressed_header.version = chast::kFileStreamVersionCompressed;
    uint8_t compressed_wire[chast::kFileStreamHeaderSize]{};
    chast::encode_file_stream_header(compressed_header, compressed_wire);
    check(chast::decode_file_stream_header(compressed_wire, sizeof(compressed_wire),
                                           got_header, &error) &&
              got_header.transfer_id == 11 && got_header.offset == 0 &&
              got_header.version == chast::kFileStreamVersionCompressed,
          "CFIL v2 header round-trips");
    uint8_t resumed_compressed[chast::kFileStreamHeaderSize]{};
    std::memcpy(resumed_compressed, compressed_wire, sizeof(resumed_compressed));
    resumed_compressed[16] = 1;  // offset byte
    check(!chast::decode_file_stream_header(resumed_compressed, sizeof(resumed_compressed),
                                            got_header, &error),
          "a CFIL v2 stream with a nonzero offset is rejected");

    chast::FileBlockHeader block;
    block.stored_size = 1000;
    block.raw_size = 4096;
    block.compressed = true;
    uint8_t block_wire[chast::kFileBlockHeaderSize]{};
    chast::encode_file_block_header(block, block_wire);
    chast::FileBlockHeader got_block;
    check(chast::decode_file_block_header(block_wire, sizeof(block_wire), got_block, &error) &&
              got_block.stored_size == 1000 && got_block.raw_size == 4096 &&
              got_block.compressed,
          "CFIL block header round-trips a compressed block");
    chast::encode_file_block_header(chast::FileBlockHeader{512, 512, false}, block_wire);
    check(chast::decode_file_block_header(block_wire, sizeof(block_wire), got_block, &error) &&
              got_block.stored_size == 512 && got_block.raw_size == 512 &&
              !got_block.compressed,
          "CFIL block header round-trips a raw block");
    uint8_t bad_block[chast::kFileBlockHeaderSize]{};
    std::memcpy(bad_block, block_wire, sizeof(bad_block));
    bad_block[8] = 0x80;
    check(!chast::decode_file_block_header(bad_block, sizeof(bad_block), got_block, &error),
          "CFIL block header with unknown flags is rejected");
    chast::encode_file_block_header(chast::FileBlockHeader{1000, 4096, false}, bad_block);
    check(!chast::decode_file_block_header(bad_block, sizeof(bad_block), got_block, &error),
          "a raw CFIL block with mismatched sizes is rejected");
    chast::encode_file_block_header(
        chast::FileBlockHeader{0, chast::kFileBlockMaxRawBytes, true}, bad_block);
    check(!chast::decode_file_block_header(bad_block, sizeof(bad_block), got_block, &error),
          "a CFIL block with a zero stored size is rejected");
    chast::encode_file_block_header(
        chast::FileBlockHeader{1024, chast::kFileBlockMaxRawBytes + 1, true}, bad_block);
    check(!chast::decode_file_block_header(bad_block, sizeof(bad_block), got_block, &error),
          "a CFIL block with an oversized raw size is rejected");
    check(!chast::decode_file_block_header(bad_block, chast::kFileBlockHeaderSize - 1,
                                           got_block, &error),
          "a truncated CFIL block header is rejected");

    check(!chast::file_compression_worthwhile("notes.txt", 4095, false) &&
              chast::file_compression_worthwhile("notes.txt", 4096, false) &&
              chast::file_compression_worthwhile("README", 65536, false),
          "file compression skips short files and keeps plain names");
    check(!chast::file_compression_worthwhile("archive.ZIP", 65536, false) &&
              !chast::file_compression_worthwhile("clip.jpg", 65536, false) &&
              !chast::file_compression_worthwhile("deep.tar.tgz", 65536, false) &&
              !chast::file_compression_worthwhile("notes.txt", 65536, true),
          "file compression skips compressed containers and clipboard copies");
    check(chast::file_compression_worthwhile("folder.tar.gz.txt", 65536, false),
          "only the final extension decides file compression");
}

void test_file_browser() {
    std::string error;

    const std::vector<uint8_t> list_message =
        chast::make_file_list_request(9, "docs/2026");
    check(list_message.size() >= chast::kControlHeaderSize &&
              list_message[4] == static_cast<uint8_t>(chast::kProtocolVersion & 0xFF) &&
              list_message[5] == static_cast<uint8_t>(chast::kProtocolVersion >> 8) &&
              list_message[6] == static_cast<uint8_t>(chast::ControlType::FileListRequest) &&
              list_message[7] == 0,
          "FileListRequest is a v30 control message of type 45");

    uint32_t request_id = 0;
    std::string directory;
    check(chast::parse_file_list_request(payload_of(list_message), request_id, directory,
                                         &error) &&
              request_id == 9 && directory == "docs/2026",
          "FileListRequest round-trips id and a relative directory");
    check(chast::parse_file_list_request(
              payload_of(chast::make_file_list_request(9, "")), request_id, directory,
              &error) &&
              request_id == 9 && directory.empty(),
          "FileListRequest round-trips the receive root");
    bool show_hidden = false;
    check(chast::parse_file_list_request(
              payload_of(chast::make_file_list_request(9, "docs", "f:a.txt", true)),
              request_id, directory, &error, nullptr, &show_hidden) &&
              request_id == 9 && directory == "docs" && show_hidden,
          "FileListRequest round-trips the hidden-entry flag");
    show_hidden = true;
    check(chast::parse_file_list_request(payload_of(chast::make_file_list_request(9, "")),
                                         request_id, directory, &error, nullptr,
                                         &show_hidden) &&
              !show_hidden,
          "FileListRequest defaults to omitting hidden entries");

    check(chast::make_file_list_request(0, "docs").empty() &&
              chast::make_file_list_request(9, "../secret").empty() &&
              chast::make_file_list_request(9, "/etc").empty() &&
              chast::make_file_list_request(9, "docs\\2026").empty() &&
              chast::make_file_list_request(9, "C:/Windows").empty() &&
              chast::make_file_list_request(9, "docs/./2026").empty() &&
              chast::make_file_list_request(9, "docs//2026").empty(),
          "the FileListRequest maker refuses zero ids and unpinned paths");

    check(chast::valid_file_browser_path("") &&
              chast::valid_file_browser_path("photos/2026") &&
              !chast::valid_file_browser_path(".") &&
              !chast::valid_file_browser_path("a/..") &&
              !chast::valid_file_browser_path(std::string("a\xFF", 2)) &&
              !chast::valid_file_browser_path(std::string("a\0b", 3)) &&
              !chast::valid_file_browser_path("a:b"),
          "the browser path check accepts plain relative directories only");

    auto rejects_list_request = [&](std::vector<uint8_t> payload, const char* what) {
        uint32_t id = 0;
        std::string dir;
        check(!chast::parse_file_list_request(payload, id, dir, &error), what);
    };
    std::vector<uint8_t> zero_list_id = payload_of(list_message);
    zero_list_id[0] = zero_list_id[1] = zero_list_id[2] = zero_list_id[3] = 0;
    rejects_list_request(std::move(zero_list_id),
                         "FileListRequest with a zero id is rejected");
    // The maker refuses a traversal path, so build the wire form by hand.
    std::vector<uint8_t> traversal_request{9, 0, 0, 0, 9, 0};
    const char traversal[] = "../secret";
    traversal_request.insert(traversal_request.end(), traversal, traversal + 9);
    rejects_list_request(std::move(traversal_request),
                         "FileListRequest with .. is rejected");
    std::vector<uint8_t> trailing_request = payload_of(list_message);
    trailing_request.push_back(0x55);
    rejects_list_request(std::move(trailing_request),
                         "FileListRequest with trailing bytes is rejected");
    std::vector<uint8_t> unknown_flags = payload_of(list_message);
    unknown_flags.back() = 0x02;
    rejects_list_request(std::move(unknown_flags),
                         "FileListRequest with unknown flags is rejected");

    chast::FileListResult result;
    result.request_id = 9;
    result.truncated = true;
    chast::FileListEntry folder;
    folder.name = "photos";
    folder.modified_ms = 1730000000000;
    folder.directory = true;
    chast::FileListEntry file;
    file.name = "notes-\xE6\x8A\xA5\xE5\x91\x8A.txt";
    file.size = 42;
    file.modified_ms = 1730000001000;
    result.entries = {folder, file};
    result.next_cursor = chast::file_list_cursor(file);
    chast::FileListResult got_list;
    check(chast::parse_file_list_result(payload_of(chast::make_file_list_result(result)),
                                        got_list, &error) &&
              got_list.request_id == 9 && got_list.code == chast::FileCode::Ok &&
              got_list.truncated && got_list.next_cursor == result.next_cursor && got_list.entries.size() == 2 &&
              got_list.entries[0].name == "photos" && got_list.entries[0].directory &&
              got_list.entries[0].modified_ms == 1730000000000 &&
              got_list.entries[1].name == file.name && !got_list.entries[1].directory &&
              got_list.entries[1].size == 42 &&
              got_list.entries[1].modified_ms == 1730000001000,
          "FileListResult round-trips entries, sizes, mtimes and the truncation flag");

    chast::FileListResult refused;
    refused.request_id = 9;
    refused.code = chast::FileCode::Refused;
    refused.reason = "file transfer is disabled";
    check(chast::parse_file_list_result(payload_of(chast::make_file_list_result(refused)),
                                        got_list, &error) &&
              got_list.code == chast::FileCode::Refused && got_list.entries.empty() &&
              !got_list.truncated && got_list.reason == refused.reason,
          "a refused FileListResult carries its reason and no entries");

    chast::FileListResult stray_entries = result;
    stray_entries.code = chast::FileCode::NotFound;
    check(chast::make_file_list_result(stray_entries).empty(),
          "the FileListResult maker refuses a refusal with entries");
    chast::FileListResult too_many;
    too_many.request_id = 9;
    too_many.entries.resize(chast::kMaxFileListEntries + 1);
    for (chast::FileListEntry& entry : too_many.entries) {
        entry.name = "a";
    }
    check(chast::make_file_list_result(too_many).empty(),
          "the FileListResult maker refuses more than the protocol entry limit");
    chast::FileListResult bad_name = result;
    bad_name.entries.resize(1);
    bad_name.entries[0].name = "photos/2026";
    check(chast::make_file_list_result(bad_name).empty(),
          "the FileListResult maker refuses an entry name with a separator");

    auto rejects_list_result = [&](std::vector<uint8_t> payload, const char* what) {
        chast::FileListResult dropped;
        check(!chast::parse_file_list_result(std::move(payload), dropped, &error), what);
    };
    std::vector<uint8_t> ok_list = payload_of(chast::make_file_list_result(result));
    std::vector<uint8_t> busy_with_entries = ok_list;
    busy_with_entries[4] = static_cast<uint8_t>(chast::FileCode::Refused);
    rejects_list_result(std::move(busy_with_entries),
                        "a refused FileListResult with entries is rejected");
    std::vector<uint8_t> unknown_list_code = ok_list;
    unknown_list_code[4] = 0xFF;
    rejects_list_result(std::move(unknown_list_code),
                        "FileListResult with an unknown code is rejected");
    std::vector<uint8_t> unknown_list_flags = ok_list;
    unknown_list_flags[5] = 0x02;
    rejects_list_result(std::move(unknown_list_flags),
                        "FileListResult with unknown flags is rejected");
    // id(4) code(1) flags(1) reason length(2), then the entry count.
    std::vector<uint8_t> counted_list{9, 0, 0, 0, 0, 0, 0, 0, 1, 4};  // 1025 entries
    rejects_list_result(std::move(counted_list),
                        "FileListResult past the entry limit is rejected");
    std::vector<uint8_t> slash_name = ok_list;
    slash_name[12] = '/';  // the first entry name follows its u16 length
    rejects_list_result(std::move(slash_name),
                        "FileListResult with a separator in an entry name is rejected");
    std::vector<uint8_t> entry_flags = ok_list;
    entry_flags[entry_flags.size() - result.next_cursor.size() - 3] = 0x02;
    rejects_list_result(std::move(entry_flags),
                        "FileListResult with unknown entry flags is rejected");
    std::vector<uint8_t> trailing_list = ok_list;
    trailing_list.push_back(0x55);
    rejects_list_result(std::move(trailing_list),
                        "FileListResult with trailing bytes is rejected");
    std::vector<uint8_t> cut_list = ok_list;
    cut_list.pop_back();
    rejects_list_result(std::move(cut_list), "a truncated FileListResult is rejected");

    std::string continuation;
    check(chast::parse_file_list_request(payload_of(chast::make_file_list_request(10, "docs", result.next_cursor)),
              request_id, directory, &error, &continuation) && continuation == result.next_cursor,
          "paged directory requests preserve the continuation key");
    check(chast::make_file_list_request(10, "docs", "f:../escape").empty() &&
              chast::make_file_list_request(10, "docs", "x:name").empty(),
          "continuations cannot contain paths or unknown entry types");
    auto invalid_page = result;
    invalid_page.next_cursor = "f:other";
    check(chast::make_file_list_result(invalid_page).empty(), "a page cursor must name its last entry");
    invalid_page = result;
    invalid_page.entries.push_back(file);
    check(chast::make_file_list_result(invalid_page).empty(), "directory pages reject duplicate or unordered entries");

    uint32_t download_id = 0;
    std::string path;
    check(chast::parse_file_download_request(
              payload_of(chast::make_file_download_request(11, "docs/report.pdf")),
              download_id, path, &error) &&
              download_id == 11 && path == "docs/report.pdf",
          "FileDownloadRequest round-trips id and a relative file path");
    check(chast::make_file_download_request(0, "a.txt").empty() &&
              chast::make_file_download_request(11, "").empty() &&
              chast::make_file_download_request(11, "../a.txt").empty() &&
              chast::make_file_download_request(11, "C:/a.txt").empty() &&
              chast::make_file_download_request(11, "docs\\a.txt").empty(),
          "the FileDownloadRequest maker refuses zero ids, empty and unpinned paths");

    auto rejects_download_request = [&](std::vector<uint8_t> payload, const char* what) {
        uint32_t id = 0;
        std::string file_path;
        check(!chast::parse_file_download_request(std::move(payload), id, file_path, &error),
              what);
    };
    std::vector<uint8_t> traversal_download{11, 0, 0, 0, 8, 0};
    const char traversal_file[] = "../a.txt";
    traversal_download.insert(traversal_download.end(), traversal_file,
                              traversal_file + 8);
    rejects_download_request(std::move(traversal_download),
                             "FileDownloadRequest with .. is rejected");
    std::vector<uint8_t> empty_download_path{11, 0, 0, 0, 0, 0};
    rejects_download_request(std::move(empty_download_path),
                             "FileDownloadRequest without a path is rejected");

    chast::FileDownloadResult download;
    download.request_id = 11;
    download.transfer_id = 70;
    chast::FileDownloadResult got_download;
    check(chast::parse_file_download_result(
              payload_of(chast::make_file_download_result(download)), got_download, &error) &&
              got_download.request_id == 11 && got_download.transfer_id == 70 &&
              got_download.code == chast::FileCode::Ok,
          "FileDownloadResult round-trips the transfer id");
    download.transfer_id = 0;
    download.code = chast::FileCode::NotFound;
    download.reason = "no such file";
    check(chast::parse_file_download_result(
              payload_of(chast::make_file_download_result(download)), got_download, &error) &&
              got_download.code == chast::FileCode::NotFound &&
              got_download.transfer_id == 0 && got_download.reason == download.reason,
          "a refused FileDownloadResult carries its reason and no transfer id");
    chast::FileDownloadResult ok_without_id;
    ok_without_id.request_id = 11;
    check(chast::make_file_download_result(ok_without_id).empty(),
          "the FileDownloadResult maker refuses Ok without a transfer id");
    chast::FileDownloadResult refusal_with_id = download;
    refusal_with_id.transfer_id = 70;
    check(chast::make_file_download_result(refusal_with_id).empty(),
          "the FileDownloadResult maker refuses a refusal with a transfer id");

    auto rejects_download_result = [&](std::vector<uint8_t> payload, const char* what) {
        chast::FileDownloadResult dropped;
        check(!chast::parse_file_download_result(std::move(payload), dropped, &error), what);
    };
    std::vector<uint8_t> ok_download = payload_of(chast::make_file_download_result(
        chast::FileDownloadResult{11, 70, chast::FileCode::Ok, {}}));
    std::vector<uint8_t> mismatched_download = ok_download;
    mismatched_download[8] = static_cast<uint8_t>(chast::FileCode::NotFound);
    rejects_download_result(std::move(mismatched_download),
                            "a FileDownloadResult whose code and id disagree is rejected");
    std::vector<uint8_t> unknown_download_code = ok_download;
    unknown_download_code[8] = 0xFF;
    rejects_download_result(std::move(unknown_download_code),
                            "FileDownloadResult with an unknown code is rejected");
    std::vector<uint8_t> trailing_download = ok_download;
    trailing_download.push_back(0x55);
    rejects_download_result(std::move(trailing_download),
                            "FileDownloadResult with trailing bytes is rejected");

    uint32_t op_id = 0;
    chast::FileOperation op = chast::FileOperation::Remove;
    std::string op_path;
    std::string op_name;
    check(chast::parse_file_op_request(
              payload_of(chast::make_file_op_request(13, chast::FileOperation::Rename,
                                                     "docs/a.txt", "b.txt")),
              op_id, op, op_path, op_name, &error) &&
              op_id == 13 && op == chast::FileOperation::Rename &&
              op_path == "docs/a.txt" && op_name == "b.txt",
          "FileOpRequest round-trips a rename");
    check(chast::parse_file_op_request(
              payload_of(chast::make_file_op_request(
                  13, chast::FileOperation::MakeDirectory, "docs/new", "")),
              op_id, op, op_path, op_name, &error) &&
              op_id == 13 && op == chast::FileOperation::MakeDirectory &&
              op_path == "docs/new" && op_name.empty(),
          "FileOpRequest round-trips a folder creation");
    check(chast::parse_file_op_request(
              payload_of(chast::make_file_op_request(
                  13, chast::FileOperation::RemoveTree, "docs/tree", "")),
              op_id, op, op_path, op_name, &error) &&
              op_id == 13 && op == chast::FileOperation::RemoveTree &&
              op_path == "docs/tree" && op_name.empty(),
          "FileOpRequest round-trips a recursive folder removal");
    check(chast::make_file_op_request(0, chast::FileOperation::Remove, "a", "").empty() &&
              chast::make_file_op_request(13, chast::FileOperation::Remove, "", "").empty() &&
              chast::make_file_op_request(13, chast::FileOperation::Remove, "../a", "")
                  .empty() &&
              chast::make_file_op_request(13, chast::FileOperation::Remove, "a", "b")
                  .empty() &&
              chast::make_file_op_request(13, chast::FileOperation::Rename, "a", "").empty() &&
              chast::make_file_op_request(13, chast::FileOperation::Rename, "a", "../b")
                  .empty() &&
              chast::make_file_op_request(13, chast::FileOperation::Rename, "a", "b/c")
                  .empty() &&
              chast::make_file_op_request(13, chast::FileOperation::Rename, "a", ".").empty() &&
              chast::make_file_op_request(13, static_cast<chast::FileOperation>(7), "a", "")
                  .empty(),
          "the FileOpRequest maker refuses zero ids, unpinned paths and mismatched names");

    auto rejects_op_request = [&](std::vector<uint8_t> payload, const char* what) {
        uint32_t id = 0;
        chast::FileOperation dropped_op = chast::FileOperation::Remove;
        std::string dropped_path;
        std::string dropped_name;
        check(!chast::parse_file_op_request(std::move(payload), id, dropped_op,
                                            dropped_path, dropped_name, &error),
              what);
    };
    std::vector<uint8_t> unknown_op = payload_of(chast::make_file_op_request(
        13, chast::FileOperation::RemoveTree, "a", ""));
    unknown_op[4] = static_cast<uint8_t>(chast::FileOperation::RemoveTree) + 1;
    rejects_op_request(std::move(unknown_op),
                       "FileOpRequest with an operation past RemoveTree is rejected");
    std::vector<uint8_t> trailing_op = payload_of(chast::make_file_op_request(
        13, chast::FileOperation::Remove, "a", ""));
    trailing_op.push_back(0x55);
    rejects_op_request(std::move(trailing_op),
                       "FileOpRequest with trailing bytes is rejected");
    std::vector<uint8_t> slash_new_name = payload_of(chast::make_file_op_request(
        13, chast::FileOperation::Rename, "a", "b"));
    slash_new_name.back() = '/';
    rejects_op_request(std::move(slash_new_name),
                       "FileOpRequest with a separator in the new name is rejected");

    chast::FileOpResult op_result;
    op_result.request_id = 13;
    op_result.code = chast::FileCode::Refused;
    op_result.reason = "the folder is not empty";
    chast::FileOpResult got_op;
    check(chast::parse_file_op_result(
              payload_of(chast::make_file_op_result(op_result)), got_op, &error) &&
              got_op.request_id == 13 && got_op.code == chast::FileCode::Refused &&
              got_op.reason == op_result.reason,
          "FileOpResult round-trips a refusal and its reason");
    op_result.request_id = 0;
    check(chast::make_file_op_result(op_result).empty(),
          "the FileOpResult maker refuses a zero request id");
    std::vector<uint8_t> ok_op = payload_of(chast::make_file_op_result(
        chast::FileOpResult{13, chast::FileCode::Ok, {}}));
    ok_op[4] = 0xFF;
    chast::FileOpResult dropped_op;
    check(!chast::parse_file_op_result(std::move(ok_op), dropped_op, &error),
          "FileOpResult with an unknown code is rejected");
}

void test_clipboard_container() {
    std::string error;
    chast::ClipboardContent content;
    content.seq = 0x123456789abcdef0ull;
    chast::ClipboardFormatData text;
    text.format = chast::ClipboardFormat::Text;
    const std::string hello = "hello \xE4\xB8\x96\xE7\x95\x8C";
    text.data.assign(hello.begin(), hello.end());
    content.formats.push_back(text);

    chast::ClipboardFormatData html;
    html.format = chast::ClipboardFormat::Html;
    const std::string markup =
        "Version:0.9\r\nStartHTML:0000000105\r\nEndHTML:0000000200\r\n"
        "<html><body><b>hello</b></body></html>";
    html.data.assign(markup.begin(), markup.end());
    content.formats.push_back(html);

    chast::ClipboardFormatData rtf;
    rtf.format = chast::ClipboardFormat::Rtf;
    const std::string rtf_text = "{\\rtf1\\ansi hello}";
    rtf.data.assign(rtf_text.begin(), rtf_text.end());
    content.formats.push_back(rtf);

    chast::ClipboardFormatData dib;
    dib.format = chast::ClipboardFormat::Dib;
    dib.data.assign(44, 0);
    // BITMAPINFOHEADER: 40-byte header, 1x1, 32 bpp, one pixel after it.
    dib.data[0] = 40;
    dib.data[4] = 1;
    dib.data[8] = 1;
    dib.data[12] = 1;  // planes
    dib.data[14] = 32; // bit count
    content.formats.push_back(dib);

    chast::ClipboardFormatData png;
    png.format = chast::ClipboardFormat::Png;
    const uint8_t png_pixels[16] = {
        10, 20, 30, 255, 40, 50, 60, 255,
        70, 80, 90, 255, 100, 110, 120, 255};
    check(chast::encode_png_bgra(png_pixels, 2, 2, 8, png.data, &error) &&
              !png.data.empty(),
          "the clipboard PNG fixture is encoded");
    content.formats.push_back(png);

    chast::ClipboardFormatData svg;
    svg.format = chast::ClipboardFormat::Svg;
    const std::string svg_markup =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"2\" height=\"2\">"
        "<path fill=\"#fff\" d=\"M0 0h2v2H0z\"/></svg>";
    svg.data.assign(svg_markup.begin(), svg_markup.end());
    content.formats.push_back(svg);

    const uint64_t hash = chast::clipboard_content_hash(content);
    check(hash != 0, "clipboard content hashes to a non-zero value");
    chast::ClipboardContent reordered = content;
    std::swap(reordered.formats[0], reordered.formats[4]);
    check(chast::clipboard_content_hash(reordered) == hash,
          "the clipboard hash ignores entry order");

    const std::vector<uint8_t> stream = chast::encode_clipboard_stream(content);
    check(!stream.empty() &&
              std::memcmp(stream.data(), chast::kClipboardStreamMagic, 4) == 0 &&
              stream[4] == chast::kClipboardStreamVersion,
          "CCLB stream starts with its magic and version");
    chast::ClipboardContent decoded;
    check(chast::decode_clipboard_stream(stream.data(), stream.size(), decoded, &error),
          "CCLB stream round-trips");
    check(decoded.seq == content.seq && decoded.hash == hash && decoded.formats.size() == 6 &&
              decoded.formats[0].format == chast::ClipboardFormat::Text &&
              decoded.formats[1].format == chast::ClipboardFormat::Html &&
              decoded.formats[2].format == chast::ClipboardFormat::Rtf &&
              decoded.formats[3].format == chast::ClipboardFormat::Dib &&
              decoded.formats[4].format == chast::ClipboardFormat::Png &&
              decoded.formats[5].format == chast::ClipboardFormat::Svg &&
              decoded.formats[0].data == text.data &&
              decoded.formats[1].data == html.data &&
              decoded.formats[3].data == dib.data &&
              decoded.formats[4].data == png.data && decoded.formats[5].data == svg.data,
          "CCLB stream keeps every format and byte");

    auto alters = [&](size_t at, uint8_t value, const char* what) {
        std::vector<uint8_t> broken = stream;
        broken[at] = value;
        chast::ClipboardContent dropped;
        check(!chast::decode_clipboard_stream(broken.data(), broken.size(), dropped, &error),
              what);
    };
    alters(8, static_cast<uint8_t>(stream[8] ^ 0xFF), "a CCLB with a wrong hash is rejected");
    alters(4, 4, "a v4 CCLB is rejected by the v5 decoder");
    alters(5, 9, "a CCLB with too many formats is rejected");
    chast::ClipboardContent dropped;
    check(!chast::decode_clipboard_stream(stream.data(), stream.size() - 1, dropped, &error),
          "a truncated CCLB is rejected");

    std::vector<uint8_t> trailing = stream;
    trailing.push_back(0);
    check(!chast::decode_clipboard_stream(trailing.data(), trailing.size(), dropped, &error),
          "a CCLB with trailing bytes is rejected");

    chast::ClipboardContent duplicate = content;
    duplicate.formats.insert(duplicate.formats.begin() + 1, text);
    check(chast::encode_clipboard_stream(duplicate).empty(),
          "the encoder refuses duplicate clipboard formats");

    chast::ClipboardContent bad_text;
    chast::ClipboardFormatData nul_text;
    nul_text.format = chast::ClipboardFormat::Text;
    nul_text.data = {'a', 0, 'b'};
    bad_text.formats.push_back(nul_text);
    check(chast::encode_clipboard_stream(bad_text).empty(),
          "the encoder refuses clipboard text with a NUL");

    chast::ClipboardContent bad_dib;
    chast::ClipboardFormatData short_dib;
    short_dib.format = chast::ClipboardFormat::Dib;
    short_dib.data.assign(40, 0);
    short_dib.data[0] = 40;
    bad_dib.formats.push_back(short_dib);
    check(chast::encode_clipboard_stream(bad_dib).empty(),
          "the encoder refuses a DIB with no picture size");

    auto rejects_dib = [&](std::vector<uint8_t> bytes, const char* what) {
        chast::ClipboardContent candidate;
        chast::ClipboardFormatData entry;
        entry.format = chast::ClipboardFormat::Dib;
        entry.data = std::move(bytes);
        candidate.formats.push_back(std::move(entry));
        check(!chast::valid_clipboard_content(candidate, &error), what);
    };
    std::vector<uint8_t> truncated = dib.data;
    truncated.pop_back();
    rejects_dib(std::move(truncated),
                "a DIB shorter than the pixels its header promises is rejected");
    std::vector<uint8_t> widened = dib.data;
    widened[4] = 0x88;
    widened[5] = 0x13;  // width 5000, still inside the 8192 cap
    rejects_dib(std::move(widened),
                "a DIB whose width outruns its pixel data is rejected");
    std::vector<uint8_t> odd_bits = dib.data;
    odd_bits[14] = 7;
    rejects_dib(std::move(odd_bits), "a DIB with an unusable bit count is rejected");
    std::vector<uint8_t> oversized = dib.data;
    oversized[4] = 0x01;
    oversized[5] = 0x20;  // width 8193
    rejects_dib(std::move(oversized), "a DIB wider than the dimension cap is rejected");
    std::vector<uint8_t> no_palette = dib.data;
    no_palette[14] = 8;
    rejects_dib(std::move(no_palette),
                "a DIB whose color table is missing is rejected");
    check(chast::valid_clipboard_dib(dib.data, &error),
          "the public DIB validator accepts the source image");

    auto rejects_png = [&](std::vector<uint8_t> bytes, const char* what) {
        chast::ClipboardContent candidate;
        chast::ClipboardFormatData entry;
        entry.format = chast::ClipboardFormat::Png;
        entry.data = std::move(bytes);
        candidate.formats.push_back(std::move(entry));
        check(!chast::valid_clipboard_content(candidate, &error), what);
    };
    std::vector<uint8_t> bad_signature = png.data;
    bad_signature[1] ^= 0xFF;
    rejects_png(std::move(bad_signature), "a PNG with a bad signature is rejected");
    std::vector<uint8_t> truncated_png = png.data;
    truncated_png.pop_back();
    rejects_png(std::move(truncated_png), "a truncated PNG is rejected");
    std::vector<uint8_t> bad_png_crc = png.data;
    bad_png_crc.back() ^= 0xFF;
    rejects_png(std::move(bad_png_crc), "a PNG with a bad CRCs is rejected");
    std::vector<uint8_t> trailing_png = png.data;
    trailing_png.push_back(0);
    rejects_png(std::move(trailing_png), "bytes after a PNG IEND are rejected");
    std::vector<uint8_t> wide_pixels(
        static_cast<size_t>(chast::kMaxClipboardPngDimension + 1) * 4, 0);
    std::vector<uint8_t> wide_png;
    check(chast::encode_png_bgra(wide_pixels.data(),
                                 chast::kMaxClipboardPngDimension + 1, 1,
                                 (chast::kMaxClipboardPngDimension + 1) * 4,
                                 wide_png, &error),
          "an oversized PNG fixture is encoded");
    rejects_png(std::move(wide_png), "a PNG wider than the dimension cap is rejected");

    auto rejects_svg = [&](std::string markup, const char* what) {
        chast::ClipboardContent candidate;
        chast::ClipboardFormatData entry;
        entry.format = chast::ClipboardFormat::Svg;
        entry.data.assign(markup.begin(), markup.end());
        candidate.formats.push_back(std::move(entry));
        check(!chast::valid_clipboard_content(candidate, &error), what);
    };
    rejects_svg("<svg>", "an SVG with an unclosed root is rejected");
    rejects_svg("<!DOCTYPE svg [<!ENTITY x SYSTEM 'file:///secret'>]>"
                "<svg xmlns='http://www.w3.org/2000/svg'>&x;</svg>",
                "SVG external entities and DTDs are rejected");
    rejects_svg("<svg xmlns='http://www.w3.org/2000/svg'>"
                "<script>alert(1)</script></svg>",
                "SVG scripts are rejected");
    rejects_svg("<svg xmlns='http://www.w3.org/2000/svg' onload='alert(1)'/>",
                "SVG event handlers are rejected");
    rejects_svg("<svg xmlns='http://www.w3.org/2000/svg'>"
                "<image href='https://example.invalid/pixel.svg'/></svg>",
                "SVG external image resources are rejected");
    rejects_svg("<svg xmlns='http://www.w3.org/2000/svg'><style>*{fill:red}</style></svg>",
                "SVG stylesheet elements are rejected");

    // A rich item's text rides the CCLB stream, not the legacy control
    // message, so it must not inherit that message's 256 KiB limit.
    check(chast::kMaxClipboardTextBytes > chast::kMaxClipboardBytes,
          "the stream text limit exceeds the legacy control message limit");
    const std::string large_text(chast::kMaxClipboardTextBytes, 'L');
    chast::ClipboardContent large;
    chast::ClipboardFormatData large_entry;
    large_entry.format = chast::ClipboardFormat::Text;
    large_entry.data.assign(large_text.begin(), large_text.end());
    large.formats.push_back(std::move(large_entry));
    check(chast::valid_clipboard_content(large, &error),
          "clipboard text at the stream limit validates");
    const std::vector<uint8_t> large_stream = chast::encode_clipboard_stream(large);
    chast::ClipboardContent large_decoded;
    check(!large_stream.empty() &&
              chast::decode_clipboard_stream(large_stream.data(), large_stream.size(),
                                             large_decoded, &error) &&
              large_decoded.formats.size() == 1 && large_decoded.text() == large_text,
          "clipboard text at the stream limit round-trips");
    check(large_stream.size() < large_text.size() / 2 &&
              large_stream[chast::kClipboardStreamHeaderSize + 1] ==
                  chast::kClipboardEntryFlagCompressed,
          "a repetitive clipboard item travels compressed");
    {
        std::vector<uint8_t> broken = large_stream;
        broken[chast::kClipboardStreamHeaderSize + chast::kClipboardEntryHeaderSize] ^= 0xFF;
        chast::ClipboardContent rejected;
        check(!chast::decode_clipboard_stream(broken.data(), broken.size(), rejected, &error),
              "a CCLB with a corrupt compressed payload is rejected");
    }
    {
        chast::ClipboardContent tiny;
        chast::ClipboardFormatData entry;
        entry.format = chast::ClipboardFormat::Text;
        entry.data.assign({'o', 'k'});
        tiny.formats.push_back(std::move(entry));
        const std::vector<uint8_t> raw_stream = chast::encode_clipboard_stream(tiny);
        check(raw_stream.size() ==
                  chast::kClipboardStreamHeaderSize + chast::kClipboardEntryHeaderSize + 2 &&
                  raw_stream[chast::kClipboardStreamHeaderSize + 1] == 0,
              "a small clipboard item stays uncompressed");
    }
    large.formats.front().data.push_back('L');
    check(!chast::valid_clipboard_content(large, &error),
          "clipboard text past the stream limit is rejected");

    // The transport admits one CCLB stream of kMaxClipboardTotalBytes of raw
    // payload plus its framing. A copy that carries both images at their
    // format limits is the largest item a sender can produce; a 96 MiB receive
    // budget aborted it mid-stream even though the content was valid.
    {
        const auto append_be32 = [](std::vector<uint8_t>& out, uint32_t value) {
            out.push_back(static_cast<uint8_t>(value >> 24));
            out.push_back(static_cast<uint8_t>(value >> 16));
            out.push_back(static_cast<uint8_t>(value >> 8));
            out.push_back(static_cast<uint8_t>(value));
        };
        const auto append_chunk = [&append_be32](std::vector<uint8_t>& out, const char (&type)[5],
                                                 const std::vector<uint8_t>& payload) {
            append_be32(out, static_cast<uint32_t>(payload.size()));
            const size_t start = out.size();
            out.insert(out.end(), type, type + 4);
            out.insert(out.end(), payload.begin(), payload.end());
            append_be32(out, clipboard_test_crc(out.data() + start, payload.size() + 4));
        };
        // Framing only: IHDR 4096x4096, one IDAT of incompressible filler and
        // IEND. The receive bound protects the framing validator, which never
        // decodes these pixels.
        const auto build_png = [&](size_t total_bytes) {
            std::vector<uint8_t> ihdr;
            append_be32(ihdr, 4096);
            append_be32(ihdr, 4096);
            for (const uint8_t byte : {uint8_t{8}, uint8_t{6}, uint8_t{0}, uint8_t{0}, uint8_t{0}}) {
                ihdr.push_back(byte);
            }
            // Signature (8) + IHDR (25) + IDAT header (12) + IEND (12).
            std::vector<uint8_t> idat(total_bytes - 57);
            uint32_t value = 0x9E3779B9u;
            for (uint8_t& byte : idat) {
                value = value * 1664525u + 1013904223u;
                byte = static_cast<uint8_t>(value >> 24);
            }
            std::vector<uint8_t> data;
            data.reserve(total_bytes);
            static constexpr uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
            data.insert(data.end(), kSignature, kSignature + sizeof(kSignature));
            append_chunk(data, "IHDR", ihdr);
            append_chunk(data, "IDAT", idat);
            append_chunk(data, "IEND", {});
            return data;
        };
        const auto write_u32 = [](std::vector<uint8_t>& out, size_t at, uint32_t value) {
            for (int i = 0; i < 4; ++i) {
                out[at + i] = static_cast<uint8_t>(value >> (8 * i));
            }
        };

        chast::ClipboardContent packed;
        chast::ClipboardFormatData packed_text;
        packed_text.format = chast::ClipboardFormat::Text;
        packed_text.data.resize(chast::kMaxClipboardTextBytes);
        uint32_t text_value = 0x2545F491u;
        for (uint8_t& byte : packed_text.data) {
            text_value = text_value * 1664525u + 1013904223u;
            // Printable ASCII stays valid UTF-8 yet resists compression.
            byte = static_cast<uint8_t>('!' + (text_value >> 24) % 90);
        }
        packed.formats.push_back(std::move(packed_text));

        constexpr uint32_t kDibWidth = 4096;
        constexpr uint32_t kDibHeight = 2046;
        const uint32_t dib_pixels = kDibWidth * kDibHeight * 4;
        chast::ClipboardFormatData packed_dib;
        packed_dib.format = chast::ClipboardFormat::Dib;
        packed_dib.data.assign(40u + dib_pixels, 0);
        write_u32(packed_dib.data, 0, 40);  // BITMAPINFOHEADER
        write_u32(packed_dib.data, 4, kDibWidth);
        write_u32(packed_dib.data, 8, kDibHeight);
        packed_dib.data[12] = 1;   // planes
        packed_dib.data[14] = 32;  // bit count
        uint32_t dib_value = 0x6D2B79F5u;
        for (size_t i = 40; i < packed_dib.data.size(); ++i) {
            dib_value = dib_value * 1664525u + 1013904223u;
            packed_dib.data[i] = static_cast<uint8_t>(dib_value >> 24);
        }
        packed.formats.push_back(std::move(packed_dib));

        chast::ClipboardFormatData packed_png;
        packed_png.format = chast::ClipboardFormat::Png;
        packed_png.data = build_png(chast::kMaxClipboardPngBytes);
        packed.formats.push_back(std::move(packed_png));

        chast::ClipboardFormatData packed_svg;
        packed_svg.format = chast::ClipboardFormat::Svg;
        const std::string svg_start = "<svg xmlns=\"http://www.w3.org/2000/svg\">";
        const std::string svg_end = "</svg>";
        std::string svg_payload = svg_start;
        svg_payload.append(chast::kMaxClipboardSvgBytes - svg_start.size() - svg_end.size(), ' ');
        svg_payload += svg_end;
        packed_svg.data.assign(svg_payload.begin(), svg_payload.end());
        packed.formats.push_back(std::move(packed_svg));

        check(chast::valid_clipboard_content(packed, &error),
              "a two-image clipboard at the format limits validates");
        const std::vector<uint8_t> packed_stream = chast::encode_clipboard_stream(packed);
        check(!packed_stream.empty() &&
                  packed_stream.size() <= chast::kMaxClipboardTotalBytes + 64u * 1024u,
              "a two-image clipboard fits the transport stream bound");
        const uint64_t packed_raw_bytes = std::accumulate(
            packed.formats.begin(), packed.formats.end(), uint64_t{0},
            [](uint64_t total, const chast::ClipboardFormatData& entry) {
                return total + entry.data.size();
            });
        check(packed_raw_bytes > 112u * 1024u * 1024u,
              "the SVG and two-image raw item exceeds the previous 112 MiB budget");
    }
}

}  // namespace

int main(int argc, char** argv) {
    {
        using namespace chast;
        DisplayRecoveryState sent;
        sent.pending = 3; sent.restored = UINT64_MAX; sent.skipped = 2;
        sent.topology_pending = UINT32_MAX; sent.topology_restored = 9; sent.topology_skipped = UINT64_MAX;
        sent.topology_reason = "布局恢复未完成";
        sent.modes_busy = true; sent.occupancy_known = true; sent.reason = "显示设备暂不可用";
        DisplayRecoveryState got;
        std::string error;
        const auto payload = payload_of(make_display_recovery_state(sent));
        check(parse_display_recovery_state(payload, got, &error) && got == sent,
              "display recovery round-trips counts, occupancy and UTF-8 reason");
        for (size_t length = 0; length < payload.size(); ++length) {
            auto short_message = payload; short_message.resize(length);
            check(!parse_display_recovery_state(short_message, got, &error) && got == sent,
                  "truncated recovery state is rejected without altering prior state");
        }
        for (size_t byte : {40u, 41u, 42u, 43u}) {
            auto invalid = payload; invalid[byte] = 2;
            check(!parse_display_recovery_state(invalid, got, &error), "invalid recovery flag or reserved byte is rejected");
        }
        auto invalid = payload; invalid.push_back(0);
        check(!parse_display_recovery_state(invalid, got, &error), "recovery state rejects trailing data");
        sent.reason = std::string(255, 'x') + "失败";
        check(parse_display_recovery_state(payload_of(make_display_recovery_state(sent)), got, &error) &&
              got.reason == std::string(255, 'x'), "recovery reason truncation preserves UTF-8 boundaries");
        sent.reason = "\xff";
        check(make_display_recovery_state(sent).empty(), "recovery producer rejects malformed UTF-8");
        invalid = payload; invalid.back() = 0xff;
        check(!parse_display_recovery_state(invalid, got, &error), "recovery parser rejects malformed UTF-8");
        sent.reason.clear(); sent.topology_reason = std::string(255, 'y') + "失败";
        check(parse_display_recovery_state(payload_of(make_display_recovery_state(sent)), got, &error) &&
              got.topology_reason == std::string(255, 'y'), "topology reason truncation preserves UTF-8 boundaries");
        sent.topology_reason = "\xff";
        check(make_display_recovery_state(sent).empty(), "topology producer rejects malformed UTF-8");
        for (size_t byte : {44u, 46u}) {
            invalid = payload; invalid[byte] = 0xff; invalid[byte + 1] = 0xff;
            check(!parse_display_recovery_state(invalid, got, &error), "either recovery reason rejects excessive lengths");
        }
    }
    test_elevation();
    test_hello();
    test_auth_challenge();
    test_access_denied();
    test_ticket_renew();
    test_show_cursor();
    test_annotation();
    test_hello_ack();
    test_files_only_hello_ack();
    test_control_only_hello_ack();
    test_merged_hello_ack();
    test_permission_update();
    test_sas();
    test_host_actions();
    test_os_login();
    test_session_select();
    test_stream_options();
    test_remote_config();
    test_privacy_mode();
    test_display_switch();
    test_display_follow();
    test_display_modes();
    test_display_control();
    test_file_transfer();
    test_file_browser();
    test_clipboard_container();
    test_frame_header();
    test_audio_header();
    test_microphone_stream_header();
    test_audio_parser();
    test_latency_probe();
    test_clipboard();
    test_clipboard_files();
    test_chat();
    test_text_input();
    test_port_forward();
    test_terminal();
    test_camera();
    test_voice_call();
    test_screenshot_messages();
    test_cursor_update();
    test_cursor_shape_request();
    test_stream_info();
    test_input_events();
    test_identity();
    test_scancodes();
    test_injector_dry_run();
    bool live = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--live-input") {
            live = true;
        }
    }
    if (live) {
        test_live_pointer();
    }
    if (failures != 0) {
        std::printf("protocol checks FAILED (%d)\n", failures);
        return 1;
    }
    std::printf("protocol checks passed\n");
    return 0;
}
