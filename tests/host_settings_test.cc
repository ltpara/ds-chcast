// Pure-logic checks for the host settings file: no GPU, no network.

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "chast/audit_spool.h"
#include "chast/host_server.h"
#include "chast/host_settings.h"
#include "chast/quic.h"
#include "chast/wallpaper.h"
#include "service_settings.h"
#include "test_workdir.h"
#include "windows_sessions.h"

namespace {

int failures = 0;

void check(bool condition, const char* what) {
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

std::filesystem::path temp_dir() {
    return chast_test::scratch_directory("chast-settings-test");
}

void write_text(const std::filesystem::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::wstring widen_utf8(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                         static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

std::string narrow_utf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(),
                                         static_cast<int>(text.size()), nullptr, 0, nullptr,
                                         nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size,
                        nullptr, nullptr);
    return out;
}

bool same_devices(const std::vector<chast::TrustedDevice>& a,
                  const std::vector<chast::TrustedDevice>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].public_key != b[i].public_key || a[i].name != b[i].name ||
            a[i].platform != b[i].platform ||
            a[i].added_unix_seconds != b[i].added_unix_seconds ||
            a[i].last_seen_unix_seconds != b[i].last_seen_unix_seconds) {
            return false;
        }
    }
    return true;
}

bool same_access_keys(const std::vector<chast::HostSettings::AccessKeyPin>& a,
                      const std::vector<chast::HostSettings::AccessKeyPin>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].kid != b[i].kid || a[i].public_key != b[i].public_key) {
            return false;
        }
    }
    return true;
}

bool same(const chast::HostSettings& a, const chast::HostSettings& b) {
    return a.bind_address == b.bind_address && a.port == b.port && a.carrier == b.carrier &&
           a.max_viewers == b.max_viewers && a.lan_discovery == b.lan_discovery &&
           a.allow_input == b.allow_input && a.allow_clipboard == b.allow_clipboard &&
           a.clipboard_direction == b.clipboard_direction &&
           a.allow_file_transfer == b.allow_file_transfer &&
           a.allow_port_forward == b.allow_port_forward &&
           a.allow_terminal == b.allow_terminal && a.allow_record == b.allow_record &&
           a.record_incoming == b.record_incoming && a.record_directory == b.record_directory &&
           a.allow_terminal_persist == b.allow_terminal_persist &&
           a.file_receive_directory == b.file_receive_directory &&
           a.file_share_roots == b.file_share_roots &&
           a.allow_audio == b.allow_audio && a.allow_microphone == b.allow_microphone &&
           a.audio_device == b.audio_device &&
           a.voice_microphone == b.voice_microphone && a.audio_aec == b.audio_aec &&
           a.voice_aec == b.voice_aec && a.voice_noise_suppression == b.voice_noise_suppression &&
           a.audio_silence_gate_ms == b.audio_silence_gate_ms &&
           a.allow_privacy_mode == b.allow_privacy_mode &&
           a.allow_os_login == b.allow_os_login &&
           a.allow_session_select == b.allow_session_select && a.auth_mode == b.auth_mode &&
           a.allow_remote_config == b.allow_remote_config &&
           a.lock_after_session_end == b.lock_after_session_end &&
           a.keep_awake == b.keep_awake &&
           a.remove_wallpaper == b.remove_wallpaper &&
           a.auto_disconnect_minutes == b.auto_disconnect_minutes &&
           a.trusted_device_days == b.trusted_device_days &&
           a.require_approval == b.require_approval && a.password_hash == b.password_hash &&
           a.token_auth == b.token_auth &&
           a.allow_permission_change == b.allow_permission_change &&
           a.totp_secret == b.totp_secret && same_devices(a.trusted_devices, b.trusted_devices) &&
           a.ip_whitelist == b.ip_whitelist && a.token_mode == b.token_mode &&
           a.access_token == b.access_token && a.codec == b.codec &&
           a.bitrate_kbps == b.bitrate_kbps && a.framerate == b.framerate &&
           a.quality == b.quality && a.autostart == b.autostart && a.display == b.display &&
           a.virtual_display == b.virtual_display &&
           a.virtual_display_monitors == b.virtual_display_monitors &&
           a.virtual_display_resolution == b.virtual_display_resolution &&
           a.virtual_display_provider == b.virtual_display_provider &&
           a.tunnel == b.tunnel && a.server_url == b.server_url &&
           a.server_key == b.server_key && a.host_key == b.host_key &&
           a.proxy == b.proxy && a.tls_ca == b.tls_ca && a.tunnel_id == b.tunnel_id &&
           a.tunnel_old_id == b.tunnel_old_id &&
           a.tunnel_key == b.tunnel_key && a.tunnel_listen == b.tunnel_listen &&
           a.audit_spool == b.audit_spool &&
           a.upload_recordings == b.upload_recordings &&
           a.recording_upload_queue == b.recording_upload_queue &&
           a.access_issuer == b.access_issuer && a.access_kid == b.access_kid &&
           a.access_public_key == b.access_public_key &&
           same_access_keys(a.access_keys, b.access_keys);
}

void test_round_trip(const std::filesystem::path& dir) {
    const std::string path = (dir / L"round-trip" / L"host.ini").string();
    chast::HostSettings settings;
    settings.recording_upload_queue = chast::recording_upload_queue_path_for(path);
    settings.bind_address = "192.168.1.5";
    settings.port = 6100;
    settings.carrier = false;
    settings.lan_discovery = false;
    settings.max_viewers = 3;
    settings.allow_input = false;
    settings.allow_clipboard = false;
    settings.clipboard_direction = chast::ClipboardDirection::ViewerToHost;
    settings.allow_file_transfer = false;
    settings.allow_port_forward = true;
    settings.allow_terminal = true;
    settings.allow_terminal_persist = true;
    settings.allow_record = false;
    settings.record_incoming = true;
    settings.record_directory = "D:\\录像 存档\\chast";
    settings.file_receive_directory = "D:\\接收 文件\\chast";
    settings.file_share_roots = {"C:\\", "D:\\共享 文件夹\\资料"};
    settings.allow_audio = false;
    settings.allow_microphone = true;
    settings.audio_device = "{0.0.1.00000000}.{5f3a2c1b-9d4e-4a6f-8b7c-1234567890ab}";
    settings.voice_microphone = "{0.0.1.00000000}.{a1b2c3d4-1111-2222-3333-444455556666}";
    settings.audio_aec = false;
    settings.voice_aec = false;
    settings.voice_noise_suppression = false;
    settings.audio_silence_gate_ms = 0;
    settings.allow_privacy_mode = true;
    settings.allow_os_login = true;
    settings.allow_session_select = true;
    settings.allow_remote_config = true;
    settings.lock_after_session_end = true;
    settings.keep_awake = false;
    settings.remove_wallpaper = true;
    settings.auto_disconnect_minutes = 30;
    settings.trusted_device_days = 30;
    settings.auth_mode = chast::HostAuthMode::Password;
    settings.require_approval = false;
    settings.password_hash =
        "pbkdf2-sha256$210000$00112233445566778899aabbccddeeff$"
        "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
    settings.token_auth = true;
    settings.allow_permission_change = false;
    settings.totp_secret = "MFRGGZDFMZTWQ2LKNNWG23TP";
    chast::TrustedDevice phone;
    phone.public_key = {1, 2, 3, 4, 5};
    phone.name = "工作笔记本";
    phone.platform = 1;
    phone.added_unix_seconds = 1700000000;
    phone.last_seen_unix_seconds = 1700001000;
    chast::TrustedDevice tablet;
    tablet.public_key = {9, 8, 7};
    tablet.name = "tablet";
    tablet.platform = 0;
    tablet.added_unix_seconds = 1700002000;
    tablet.last_seen_unix_seconds = 1700003000;
    settings.trusted_devices = {phone, tablet};
    settings.ip_whitelist = "192.168.0.0/16, 10.0.0.0/8";
    settings.token_mode = chast::HostTokenMode::Reusable;
    settings.access_token = "ABC234XY";
    settings.codec = chast::VideoCodec::Hevc;
    settings.bitrate_kbps = 12000;
    settings.framerate = 60;
    settings.quality = 0.5f;
    settings.autostart = true;
    settings.display = 1;
    settings.virtual_display = chast::VirtualDisplayPolicy::Auto;
    settings.virtual_display_monitors = 2;
    settings.virtual_display_resolution = "2560x1440";
    settings.virtual_display_provider = "usbmmidd";
    settings.tunnel = false;
    settings.server_url = "https://rendezvous.example.com/chast";
    settings.server_key = "server secret";
    settings.host_key = "host register secret";
    settings.proxy = "socks5://127.0.0.1:10808";
    settings.tls_ca = "D:\\证书\\relay ca.pem";
    settings.tunnel_id = "devbox.office";
    settings.tunnel_old_id = "devbox.home";
    settings.tunnel_key = "host secret 123";
    settings.tunnel_listen = "127.0.0.1:46000";
    settings.audit_spool = "D:\\审计\\host.audit.jsonl";
    settings.access_issuer = "chast.example";
    settings.access_kid = "kid-2026-11";
    settings.access_public_key = "A6EHv_POEL4dcN0Y50vAmWfk1jCbpQ1fHdyGZBJVMbg";
    settings.access_keys.push_back(
        {"kid-2027-01", "QEFCQ0RFRkdISUpLTE1OT1BRUlNUVVZXWFlaW1xdXl8"});

    std::string error;
    check(chast::save_host_settings(path, settings, &error), "settings save");
    check(error.empty(), "save reports no error");

    const chast::HostSettingsLoad loaded = chast::load_host_settings(path);
    check(loaded.existed, "saved settings are found again");
    check(loaded.warning.empty(), "a saved file loads without warnings");
    check(same(loaded.settings, settings), "every setting round-trips");

    settings.codec = chast::VideoCodec::Vp9;
    const std::string vp9_path = (dir / L"round-trip" / L"vp9.ini").string();
    check(chast::save_host_settings(vp9_path, settings, &error), "vp9 settings save");
    const chast::HostSettingsLoad vp9_loaded = chast::load_host_settings(vp9_path);
    check(vp9_loaded.settings.codec == chast::VideoCodec::Vp9 && vp9_loaded.warning.empty(),
          "vp9 round-trips without a warning");
}

void test_missing_file(const std::filesystem::path& dir) {
    const chast::HostSettingsLoad loaded =
        chast::load_host_settings((dir / L"absent.ini").string());
    check(!loaded.existed, "a missing file is not reported as existing");
    check(loaded.warning.empty(), "a missing file is not a warning");
    check(loaded.settings.port == 4433 && loaded.settings.bind_address == "0.0.0.0",
          "missing file yields the documented defaults");
    check(loaded.settings.audit_spool == (dir / L"absent.audit.jsonl").string(),
          "a missing file still derives the spool next to itself");
    check(loaded.settings.carrier, "a fresh host accepts the TCP/WebSocket fallback");
    check(loaded.settings.max_viewers == 2, "a fresh host serves two viewers at once");
    check(loaded.settings.allow_input && loaded.settings.require_approval,
          "a fresh host accepts input behind an approval");
    check(loaded.settings.allow_clipboard, "a fresh host syncs the clipboard");
    check(loaded.settings.clipboard_direction == chast::ClipboardDirection::Both,
          "a fresh host uses both clipboard directions");
    check(loaded.settings.allow_file_transfer, "a fresh host accepts files");
    check(loaded.settings.file_receive_directory.empty(),
          "a fresh host uses the default receive directory");
    check(loaded.settings.file_share_roots.empty(),
          "a fresh host shares no extra folders");
    check(loaded.settings.allow_audio, "a fresh host shares the system sound");
    check(!loaded.settings.allow_microphone,
          "a fresh host does not accept the viewer microphone");
    check(!loaded.settings.allow_terminal_persist,
          "a fresh host does not keep consoles after a disconnect");
    check(loaded.settings.audio_device.empty(), "a fresh host follows the default output");
    check(loaded.settings.voice_microphone.empty(),
          "a fresh host follows the default communications microphone");
    check(loaded.settings.audio_aec, "a fresh host cancels echo out of the loopback");
    check(loaded.settings.voice_aec && loaded.settings.voice_noise_suppression,
          "a fresh host enables voice echo cancellation and noise suppression");
    check(loaded.settings.audio_silence_gate_ms == 2000,
          "a fresh host gates digital silence after two seconds");
    check(!loaded.settings.allow_privacy_mode, "a fresh host does not blank the local screen");
    check(!loaded.settings.allow_os_login, "a fresh host does not accept OS login");
    check(!loaded.settings.allow_session_select,
          "a fresh host does not allow session switching");
    check(!loaded.settings.allow_remote_config,
          "a fresh host does not let viewers change its switches");
    check(!loaded.settings.lock_after_session_end,
          "a fresh host does not lock the console after a session");
    check(loaded.settings.auto_disconnect_minutes == 0,
          "a fresh host keeps an idle session open");
    check(loaded.settings.allow_record, "a fresh host consents to viewer recording");
    check(!loaded.settings.record_incoming && loaded.settings.record_directory.empty(),
          "host recording requires local opt-in and an explicit output folder");
    check(loaded.settings.keep_awake, "a fresh host keeps authenticated remote connections awake");
    check(!loaded.settings.remove_wallpaper,
          "a fresh host keeps the operator's wallpaper");
    check(loaded.settings.virtual_display == chast::VirtualDisplayPolicy::Off,
          "a fresh host never creates a virtual display on its own");
    check(loaded.settings.virtual_display_monitors == 1 &&
              loaded.settings.virtual_display_resolution == "1920x1080" &&
              loaded.settings.virtual_display_provider == "auto",
          "a fresh host has one 1080p virtual display detected automatically");
    check(loaded.settings.token_mode == chast::HostTokenMode::OneTime,
          "a fresh host asks for a one-time token");
    check(loaded.settings.auth_mode == chast::HostAuthMode::Both,
          "a fresh host accepts a password or asks for approval");
    check(!loaded.settings.token_auth, "a fresh host does not accept access tokens");
    check(loaded.settings.allow_permission_change,
          "a fresh host lets the operator adjust permissions");
    check(loaded.settings.password_hash.empty() && loaded.settings.totp_secret.empty() &&
              loaded.settings.trusted_devices.empty() && loaded.settings.ip_whitelist.empty(),
          "a fresh host has no secrets, trusted devices or allow list");
    check(loaded.settings.tunnel, "a fresh host enables the connection service");
    check(loaded.settings.server_url.empty(), "a fresh host has no service URL");
    check(loaded.settings.tunnel_id.empty() && loaded.settings.tunnel_key.empty(),
          "a fresh host has no service identity yet");
    check(loaded.settings.tunnel_listen == "0.0.0.0:14434",
          "the tunnel listens on the documented UDP port");
}

void test_native_file_transfer_acceptance_settings(const std::filesystem::path& dir) {
    const std::string receive = (dir / L"native-acceptance-receive").string();
    const auto loaded = chast::parse_host_settings(
        "input=0\nclipboard=0\naudio=0\nfile_transfer=1\nfile_receive_dir=" +
            receive + "\n",
        (dir / L"native-acceptance.ini").string());
    check(loaded.warning.empty(),
          "native file-transfer acceptance settings use recognized keys");
    check(!loaded.settings.allow_input && !loaded.settings.allow_clipboard &&
              !loaded.settings.allow_audio && loaded.settings.allow_file_transfer,
          "native file-transfer acceptance disables input, clipboard, and audio only");
    check(loaded.settings.file_receive_directory == receive,
          "native file-transfer acceptance uses its isolated receive directory");
}

void test_invalid_values(const std::filesystem::path& dir) {
    const std::filesystem::path path = dir / "invalid.ini";
    write_text(path,
               "# hand edited\n"
               "bind=\n"
               "port=70000\n"
               "input=maybe\n"
               "clipboard=perhaps\n"
               "file_transfer=perhaps\n"
               "max_viewers=9\n"
               "audio=perhaps\n"
               "audio_device=" + std::string(1100, 'd') + "\n"
               "voice_microphone=" + std::string(1100, 'm') + "\n"
               "audio_aec=perhaps\n"
               "voice_aec=perhaps\n"
               "voice_noise_suppression=perhaps\n"
               "audio_silence_gate_ms=99999\n"
               "microphone=perhaps\n"
               "remove_wallpaper=perhaps\n"
               "privacy_mode=perhaps\n"
               "keep_awake=invalid\n"
               "clipboard_direction=typo\n"
               "auto_disconnect_minutes=20000\n"
               "record=perhaps\n"
               "record_incoming=perhaps\n"
               "approve=off\n"
               "token_mode=forever\n"
               "token=" + std::string(200, 'x') + "\n"
               "codec=vp10\n"
               "bitrate_kbps=fast\n"
               "framerate=0\n"
               "quality=2\n"
               "display=99\n"
               "virtual_display=perhaps\n"
               "virtual_display_monitors=0\n"
               "virtual_display_resolution=1920\n"
               "virtual_display_provider=nvidia\n"
               "tunnel=perhaps\n"
               "server_url=ftp://example.com\n"
               "server_key=" + std::string(300, 's') + "\n"
               "host_key=" + std::string(300, 'h') + "\n"
               "proxy=ftp://example.com:21\n"
               "tunnel_id=bad id\n"
               "tunnel_key=short\n"
               "tunnel_listen=127.0.0.1:0\n"
               "access_issuer=" + std::string(200, 'i') + "\n"
               "access_kid=" + std::string(100, 'k') + "\n"
               "access_public_key=not-a-key\n"
               "access_key=missing-colon\n"
               "access_key=kid-2027-01:not-a-key\n"
               "unknown_key=whatever\n"
               "this line has no equals\n");
    const chast::HostSettingsLoad loaded = chast::load_host_settings(path.string());
    const chast::HostSettings& settings = loaded.settings;
    check(loaded.existed, "an edited file is read");
    check(settings.bind_address == "0.0.0.0", "an empty bind falls back");
    check(settings.port == 4433, "an out-of-range port falls back");
    check(settings.allow_input, "an unparsable boolean keeps the default");
    check(settings.allow_clipboard, "an unparsable clipboard toggle keeps the default");
    check(settings.clipboard_direction == chast::ClipboardDirection::Disabled &&
              loaded.warning.find("clipboard_direction") != std::string::npos,
          "an invalid clipboard direction fails closed with a warning");
    check(settings.allow_file_transfer, "an unparsable file toggle keeps the default");
    check(settings.allow_audio, "an unparsable audio toggle keeps the default");
    check(settings.max_viewers == 2, "an out-of-range viewer cap falls back");
    check(settings.audio_device.empty(), "an oversized output id is dropped");
    check(settings.voice_microphone.empty(), "an oversized microphone id is dropped");
    check(settings.audio_aec, "an unparsable AEC toggle keeps the default");
    check(settings.voice_aec && settings.voice_noise_suppression,
          "invalid voice DSP toggles keep their defaults");
    check(settings.audio_silence_gate_ms == 2000,
          "an out-of-range silence gate falls back");
    check(!settings.allow_microphone,
          "an unparsable microphone toggle keeps the private default");
    check(!settings.allow_privacy_mode,
          "an unparsable privacy toggle keeps the private default");
    check(settings.auto_disconnect_minutes == 0,
          "an out-of-range idle timeout stays off");
    check(settings.allow_record, "an unparsable record toggle keeps the consent default");
    check(!settings.record_incoming && loaded.warning.find("record_incoming") != std::string::npos,
          "invalid host recording opt-in stays off and reports the problem");
    check(settings.keep_awake && loaded.warning.find("keep_awake") != std::string::npos,
          "an invalid keep-awake toggle retains its default and reports the problem");
    check(!settings.remove_wallpaper &&
              loaded.warning.find("remove_wallpaper") != std::string::npos,
          "an invalid wallpaper toggle stays off and reports the problem");
    check(!settings.require_approval, "a valid boolean is still applied");
    check(settings.token_mode == chast::HostTokenMode::OneTime, "an unknown token mode falls back");
    check(settings.access_token.empty(), "an oversized token is dropped");
    check(settings.codec == chast::VideoCodec::H264, "an unknown codec falls back");
    check(settings.bitrate_kbps == 0, "a non-numeric bitrate falls back");
    check(settings.framerate == 30, "a zero framerate falls back");
    check(settings.quality == 0.67f, "an out-of-range quality falls back");
    check(settings.display == chast::kDisplayAuto, "an out-of-range display falls back");
    check(settings.virtual_display == chast::VirtualDisplayPolicy::Off,
          "an unparsable virtual display policy stays off");
    check(settings.virtual_display_monitors == 1, "a zero virtual display count falls back");
    check(settings.virtual_display_resolution == "1920x1080",
          "a resolution without a height falls back");
    check(settings.virtual_display_provider == "auto",
          "an unknown virtual display provider falls back");
    check(settings.tunnel, "an unparsable tunnel toggle keeps the default");
    check(settings.server_url.empty(), "a non-http service URL is dropped");
    check(settings.server_key.empty(), "an oversized server key is dropped");
    check(settings.host_key.empty(), "an oversized host key is dropped");
    check(settings.proxy.empty(), "a non-proxy URL is dropped");
    check(settings.tunnel_id.empty(), "an invalid device id is dropped");
    check(settings.tunnel_key.empty(), "a short device key is dropped");
    check(settings.tunnel_listen == "0.0.0.0:14434", "an invalid tunnel listen falls back");
    check(settings.access_issuer.empty(), "an oversized access issuer is dropped");
    check(settings.access_kid.empty(), "an oversized access key id is dropped");
    check(settings.access_public_key.empty(), "a malformed access public key is dropped");
    check(settings.access_keys.empty() &&
              loaded.warning.find("access_key") != std::string::npos,
          "malformed rotation pins are dropped with a warning");

    for (const char* key : {"port", "input", "clipboard", "file_transfer", "audio",
                            "audio_device", "voice_microphone", "audio_aec",
                            "voice_aec", "voice_noise_suppression",
                            "audio_silence_gate_ms",
                            "microphone", "privacy_mode",
                            "auto_disconnect_minutes",
                            "record", "token_mode", "token", "codec",
                            "bitrate_kbps",
                            "framerate",
                            "quality", "display", "virtual_display", "virtual_display_monitors",
                            "virtual_display_resolution", "virtual_display_provider", "tunnel",
                            "server_url", "server_key", "host_key", "proxy", "tunnel_id",
                            "tunnel_key", "tunnel_listen", "access_issuer", "access_kid",
                            "access_public_key"}) {
        check(loaded.warning.find(key) != std::string::npos,
              (std::string("the warning names ") + key).c_str());
    }
    check(loaded.warning.find("unknown_key") == std::string::npos,
          "unknown keys are accepted silently");
    check(loaded.warning.find("without '='") != std::string::npos,
          "a line without '=' is reported");
    write_text(path, "record_incoming=1\nrecord_directory=relative-folder\n");
    const auto relative = chast::load_host_settings(path.string());
    check(!relative.settings.record_incoming && !relative.warning.empty(),
          "host recording with a relative folder is disabled visibly");
    chast::HostSettings recording;
    recording.record_incoming = true;
    std::string error;
    check(!chast::save_host_settings(path.string(), recording, &error),
          "host recording cannot be saved enabled without a folder");
    recording.record_directory = "D:\\recordings\ninput=1";
    check(!chast::save_host_settings(path.string(), recording, &error),
          "recording folder cannot inject another configuration key");
}

void test_file_share_roots(const std::filesystem::path& dir) {
    const std::filesystem::path path = dir / "shares.ini";
    const std::string share_one = narrow_utf8((dir / L"share one").wstring());
    const std::string share_two = narrow_utf8((dir / L"共享 资料").wstring());
    write_text(path, "file_share_roots=C:\\; " + share_one + " ;relative-folder; ;" +
                         share_two + "\n");
    chast::HostSettingsLoad loaded = chast::load_host_settings(path.string());
    check(loaded.settings.file_share_roots.size() == 3 &&
              loaded.settings.file_share_roots[0] == "C:\\" &&
              loaded.settings.file_share_roots[1] == share_one &&
              loaded.settings.file_share_roots[2] == share_two,
          "share roots split on semicolons and skip empty entries");
    check(loaded.warning.find("relative-folder") != std::string::npos,
          "a relative share root is reported and skipped");

    std::string many;
    for (int i = 0; i < static_cast<int>(chast::kMaxFileShares) + 2; ++i) {
        if (!many.empty()) {
            many += ';';
        }
        many += "C:\\share" + std::to_string(i);
    }
    write_text(path, "file_share_roots=" + many + "\n");
    loaded = chast::load_host_settings(path.string());
    check(loaded.settings.file_share_roots.size() == chast::kMaxFileShares &&
              loaded.warning.find("more than") != std::string::npos,
          "share roots are capped at sixteen with a warning");

    chast::HostSettings settings;
    settings.file_share_roots = {"C:\\", share_two};
    std::string error;
    check(chast::save_host_settings(path.string(), settings, &error),
          "configured share roots save");
    const chast::HostSettingsLoad saved = chast::load_host_settings(path.string());
    check(saved.warning.empty() && saved.settings.file_share_roots == settings.file_share_roots,
          "share roots round-trip through the settings file");

    settings.file_share_roots = {"relative-folder"};
    check(!chast::save_host_settings(path.string(), settings, &error),
          "a relative share root cannot be saved");
    settings.file_share_roots = {"C:\\one;two"};
    check(!chast::save_host_settings(path.string(), settings, &error),
          "a share root cannot smuggle a list separator");
    settings.file_share_roots.assign(chast::kMaxFileShares + 1, "C:\\too-many");
    check(!chast::save_host_settings(path.string(), settings, &error),
          "more than sixteen share roots cannot be saved");
}

void test_audio_settings(const std::filesystem::path& dir) {
    const std::filesystem::path path = dir / "audio.ini";
    write_text(path, "audio_device=\naudio_aec=off\naudio_silence_gate_ms=0\n");
    const chast::HostSettingsLoad empty = chast::load_host_settings(path.string());
    check(empty.warning.empty() && empty.settings.audio_device.empty() &&
              !empty.settings.audio_aec && empty.settings.audio_silence_gate_ms == 0,
          "an empty output id, AEC off and gate 0 load without warnings");

    write_text(path, "audio_device={0.0.1.00000000}.{missing}\naudio_aec=1\n"
                     "voice_microphone={0.0.1.00000000}.{unplugged-mic}\n");
    const chast::HostSettingsLoad pinned = chast::load_host_settings(path.string());
    check(pinned.warning.empty() &&
              pinned.settings.audio_device == "{0.0.1.00000000}.{missing}" &&
              pinned.settings.voice_microphone == "{0.0.1.00000000}.{unplugged-mic}" &&
              pinned.settings.audio_aec,
          "a device id that is not plugged in is preserved for the session");
}

void test_recording_upload_settings(const std::filesystem::path& dir) {
    const std::filesystem::path path = dir / L"host-recording-upload.ini";
    const std::string expected_queue = chast::recording_upload_queue_path_for(path.string());
    const auto defaults = chast::parse_host_settings("", path.string());
    check(!defaults.settings.upload_recordings &&
              defaults.settings.recording_upload_queue == expected_queue,
          "host recording archive is off by default with a path-derived queue");

    write_text(path, "upload_recordings=1\n");
    auto loaded = chast::load_host_settings(path.string());
    check(loaded.warning.empty() && loaded.settings.upload_recordings &&
              loaded.settings.recording_upload_queue == expected_queue,
          "an explicit host archive opt-in keeps its derived queue path");

    std::string serialized;
    std::string error;
    check(chast::serialize_host_settings(path.string(), loaded.settings, serialized, &error) &&
              serialized.find("upload_recordings=1\n") != std::string::npos &&
              serialized.find(expected_queue) == std::string::npos,
          "the opt-in round-trips without pinning the derived queue path");
    check(chast::save_host_settings(path.string(), loaded.settings, &error) &&
              chast::load_host_settings(path.string()).settings.upload_recordings,
          "the host archive opt-in survives an atomic settings save");

    write_text(path, "upload_recordings=perhaps\n");
    loaded = chast::load_host_settings(path.string());
    check(!loaded.settings.upload_recordings &&
              loaded.warning.find("upload_recordings") != std::string::npos,
          "a malformed archive opt-in fails closed with a warning");

    chast::HostSettings enabled;
    enabled.upload_recordings = true;
    check(!chast::serialize_host_settings("relative-host.ini", enabled, serialized, &error),
          "host archive uploads reject a relative settings path");
}

void test_tls_ca_settings(const std::filesystem::path& dir) {
    const std::filesystem::path path = dir / L"host-tls-ca.ini";
    const std::string ca_path = narrow_utf8((dir / L"private ca.pem").wstring());
    write_text(path, "tls_ca=" + ca_path + "\n");
    auto loaded = chast::load_host_settings(path.string());
    check(loaded.warning.empty() && loaded.settings.tls_ca == ca_path,
          "a private TLS CA path loads without losing UTF-8 or spaces");

    std::string serialized;
    std::string error;
    check(chast::serialize_host_settings(path.string(), loaded.settings, serialized, &error) &&
              serialized.find("tls_ca=" + ca_path + "\n") != std::string::npos,
          "a private TLS CA path serializes as a single INI value");

    write_text(path, "tls_ca=relative-ca.pem\n");
    loaded = chast::load_host_settings(path.string());
    check(!loaded.warning.empty() && loaded.settings.tls_ca == "relative-ca.pem",
          "a relative TLS CA path is retained with a warning so startup can fail closed");
    chast::HostSettings invalid;
    invalid.tls_ca = "relative-ca.pem";
    check(!chast::serialize_host_settings(path.string(), invalid, serialized, &error),
          "relative TLS CA paths cannot be saved");
}

// Only the backup bookkeeping is exercised here: every path that could touch
// the real desktop is refused before SystemParametersInfo runs.
void test_wallpaper_state(const std::filesystem::path& dir) {
    const std::filesystem::path state = dir / L"session.wallpaper";
    std::error_code ec;
    std::filesystem::remove(state, ec);

    std::string error;
    check(!chast::create_wallpaper_removal("", &error) &&
              error.find("backup path") != std::string::npos,
          "removing the wallpaper without a backup path is refused");
    check(chast::restore_abandoned_wallpaper("", &error),
          "an empty backup path restores nothing");

    error.clear();
    check(chast::restore_abandoned_wallpaper(state.string(), &error) &&
              !std::filesystem::exists(state),
          "a missing wallpaper backup is a successful restore");

    write_text(state, "# chast wallpaper backup\n");
    error.clear();
    check(chast::restore_abandoned_wallpaper(state.string(), &error) &&
              !std::filesystem::exists(state),
          "a backup without a wallpaper path is discarded");

    write_text(state, "# pending\nC:\\wallpaper.png\n");
    error.clear();
    check(!chast::create_wallpaper_removal(state.string(), &error) &&
              error.find("pending") != std::string::npos,
          "a pending backup blocks a second removal");
    check(std::filesystem::exists(state),
          "the pending backup is left for the restart restore");
    std::filesystem::remove(state, ec);
}

void test_tokens() {
    const std::string token = chast::generate_access_token();
    check(token.size() == 8, "a generated token is eight characters");
    bool alphabet = true;
    for (char c : token) {
        alphabet = alphabet && (c == '2' || c == '3' || c == '4' || c == '5' || c == '6' ||
                                c == '7' || c == '8' || c == '9' || (c >= 'A' && c <= 'Z')) &&
                   c != 'I' && c != 'O';
    }
    check(alphabet, "a generated token avoids look-alike characters");
    bool differ = false;
    for (int i = 0; i < 8 && !differ; ++i) {
        differ = chast::generate_access_token() != token;
    }
    check(differ, "generated tokens are not constant");
    check(chast::generate_access_token(16).size() == 16, "the token length is honoured");
}

void test_security_migration(const std::filesystem::path& dir) {
    const std::filesystem::path legacy = dir / "legacy.ini";
    write_text(legacy,
               "bind=0.0.0.0\n"
               "port=4433\n"
               "approve=0\n"
               "token_mode=one_time\n"
               "token=ABC234XY\n");
    chast::HostSettingsLoad loaded = chast::load_host_settings(legacy.string());
    check(loaded.settings.auth_mode == chast::HostAuthMode::Password,
          "a legacy approve=0 file migrates to password mode");
    check(!loaded.settings.require_approval, "the legacy approval mirror stays false");
    check(loaded.settings.token_auth,
          "a legacy token stays enabled until a password is configured");
    check(loaded.warning.empty(), "a legacy file needs no warning");

    const std::filesystem::path legacy_approval = dir / "legacy-approval.ini";
    write_text(legacy_approval, "approve=1\ntoken=ABC234XY\n");
    loaded = chast::load_host_settings(legacy_approval.string());
    check(loaded.settings.auth_mode == chast::HostAuthMode::Both,
          "a legacy approve=1 file migrates to both");
    check(loaded.settings.token_auth, "the migrated token authentication survives");

    const std::filesystem::path modern = dir / "modern.ini";
    write_text(modern,
               "auth_mode=click\n"
               "approve=0\n"
               "token_auth=0\n"
               "permissions=37\n"
               "input=0\n"
               "clipboard=1\n"
               "audio=0\n");
    loaded = chast::load_host_settings(modern.string());
    check(loaded.settings.auth_mode == chast::HostAuthMode::Click,
          "auth_mode wins over the legacy approve line");
    check(loaded.settings.require_approval, "the approval mirror follows the mode");
    check(!loaded.settings.token_auth, "an explicit token_auth=0 is honoured");
    check(loaded.settings.allow_input && !loaded.settings.allow_clipboard &&
              loaded.settings.allow_audio && !loaded.settings.allow_file_transfer,
          "the permissions mask wins over the legacy switches");
    check(loaded.settings.allow_privacy_mode,
          "the permissions mask carries the privacy-mode grant");
    check(loaded.settings.allow_record,
          "a mask written before the record bit keeps the consent default");

    const std::filesystem::path no_record = dir / "no-record.ini";
    write_text(no_record, "permissions=37\nrecord=0\n");
    loaded = chast::load_host_settings(no_record.string());
    check(!loaded.settings.allow_record, "an explicit record=0 revokes the consent");

    const std::filesystem::path with_record = dir / "with-record.ini";
    write_text(with_record, "permissions=37\nrecord=1\n");
    loaded = chast::load_host_settings(with_record.string());
    check(loaded.settings.allow_record,
          "an explicit record=1 survives a mask that predates the bit");

    const std::filesystem::path broken = dir / "broken-security.ini";
    write_text(broken,
               "auth_mode=magic\n"
               "approve=1\n"
               "permissions=99\n"
               "trusted_devices=not-base64:also:bad\n"
               "ip_whitelist=10.0.0.0/8,300.1.2.3/8\n"
               "password_hash=plain-text\n"
               "totp_secret=two words\n");
    loaded = chast::load_host_settings(broken.string());
    check(loaded.settings.auth_mode == chast::HostAuthMode::Both,
          "an invalid auth_mode falls back through approve");
    check(loaded.settings.trusted_devices.empty(), "a malformed trust list is dropped");
    check(loaded.settings.ip_whitelist == "10.0.0.0/8,300.1.2.3/8",
          "an invalid allow list is preserved so the policy can fail closed");
    check(loaded.settings.password_hash.empty(), "a plain-text password hash is dropped");
    check(loaded.settings.totp_secret.empty(), "a whitespace-bearing TOTP secret is dropped");
    for (const char* key : {"auth_mode", "permissions", "trusted_devices", "ip_whitelist",
                            "password_hash", "totp_secret"}) {
        check(loaded.warning.find(key) != std::string::npos,
              (std::string("the security warning names ") + key).c_str());
    }
}

void test_totp_storage() {
    std::string stored;
    std::string error;
    check(chast::protect_totp_secret("MFRGGZDFMZTWQ2LKNNWG23TP", chast::SecretScope::CurrentUser,
                                     stored, &error),
          "a TOTP secret is protected");
    check(!stored.empty() && stored.find("MFRG") == std::string::npos,
          "the protected secret does not contain the clear text");
    std::string plain;
    check(chast::unprotect_totp_secret(stored, chast::SecretScope::CurrentUser, plain, &error),
          "the TOTP secret is unprotected");
    check(plain == "MFRGGZDFMZTWQ2LKNNWG23TP", "the TOTP secret round-trips");
    std::string ignored;
    check(chast::protect_totp_secret("", chast::SecretScope::CurrentUser, ignored, &error),
          "an empty TOTP secret is allowed");
    check(ignored.empty(), "an empty TOTP secret stores nothing");
}

void test_codec_names() {
    chast::VideoCodec codec = chast::VideoCodec::H264;
    check(chast::parse_codec_setting("HEVC", codec) && codec == chast::VideoCodec::Hevc,
          "HEVC is accepted in any case");
    check(chast::parse_codec_setting("h265", codec) && codec == chast::VideoCodec::Hevc,
          "h265 is an accepted alias");
    check(chast::parse_codec_setting("avc", codec) && codec == chast::VideoCodec::H264,
          "avc is an accepted alias");
    check(chast::parse_codec_setting("AV1", codec) && codec == chast::VideoCodec::Av1,
          "AV1 is accepted in any case");
    check(chast::parse_codec_setting("vp9", codec) && codec == chast::VideoCodec::Vp9,
          "vp9 is accepted");
    check(!chast::parse_codec_setting("vp10", codec), "an unknown codec is rejected");
    check(std::string(chast::codec_setting_name(chast::VideoCodec::Hevc)) == "hevc",
          "HEVC is written as hevc");
    check(std::string(chast::codec_setting_name(chast::VideoCodec::Vp9)) == "vp9",
          "VP9 is written as vp9");
    check(std::string(chast::codec_setting_name(chast::VideoCodec::Av1)) == "av1",
          "AV1 is written as av1");
}

void test_virtual_display_settings(const std::filesystem::path& dir) {
    const std::filesystem::path path = dir / "virtual-display.ini";
    write_text(path,
               "virtual_display=ON\n"
               "virtual_display_monitors=9\n"
               "virtual_display_resolution= 2560X1440 \n"
               "virtual_display_provider=VDD\n");
    const chast::HostSettingsLoad loaded = chast::load_host_settings(path.string());
    check(loaded.settings.virtual_display == chast::VirtualDisplayPolicy::On,
          "the virtual display policy is case-insensitive");
    check(loaded.settings.virtual_display_monitors == chast::kMaxVirtualDisplayMonitors,
          "a count above the driver limit is clamped");
    check(loaded.warning.find("virtual_display_monitors") != std::string::npos,
          "the clamp is reported");
    check(loaded.settings.virtual_display_resolution == "2560x1440",
          "a resolution is normalized");
    check(loaded.settings.virtual_display_provider == "vdd",
          "a known provider is normalized");

    chast::VirtualDisplayPolicy policy = chast::VirtualDisplayPolicy::On;
    check(chast::parse_virtual_display_policy("auto", policy) &&
              policy == chast::VirtualDisplayPolicy::Auto,
          "auto parses as a policy");
    check(!chast::parse_virtual_display_policy("always", policy),
          "an unknown policy is rejected");
    std::string resolution;
    check(chast::parse_virtual_display_resolution("1920x1080", resolution) &&
              resolution == "1920x1080",
          "a 1080p resolution parses");
    check(!chast::parse_virtual_display_resolution("640x479", resolution),
          "a resolution below the minimum is rejected");
    check(!chast::parse_virtual_display_resolution("7680x4320x2", resolution),
          "a resolution with two separators is rejected");
    std::string provider;
    check(chast::parse_virtual_display_provider("usbmmidd", provider) &&
              provider == "usbmmidd",
          "the usbmmidd provider parses");
    check(!chast::parse_virtual_display_provider("parsec", provider),
          "an unknown provider is rejected");
}

void test_service_parsers() {
    std::string out;
    check(chast::parse_server_url("", out) && out.empty(), "an empty service URL is allowed");
    check(chast::parse_server_url(" 127.0.0.1:8443/ ", out) &&
              out == "http://127.0.0.1:8443",
          "a bare address gains http:// and loses its trailing slash");
    check(chast::parse_server_url("HTTPS://Example.COM/chast///", out) &&
              out == "https://Example.COM/chast",
          "the scheme is normalized and nested slashes survive");
    check(!chast::parse_server_url("ftp://example.com", out), "a non-http scheme is rejected");
    check(!chast::parse_server_url("http://example.com?x=1", out), "a query is rejected");
    check(!chast::parse_server_url("http://", out), "a URL without a host is rejected");
    check(!chast::parse_server_url("http://example.com/a b", out), "a space is rejected");

    check(chast::parse_proxy_url("", out) && out.empty(), "an empty proxy disables the setting");
    check(chast::parse_proxy_url("SOCKS5://127.0.0.1:10808/ ", out) &&
              out == "socks5://127.0.0.1:10808",
          "a socks5 proxy is normalized");
    check(chast::parse_proxy_url("http://user:pass@proxy.example:8080", out) &&
              out == "http://user:pass@proxy.example:8080",
          "proxy credentials survive parsing");
    check(chast::parse_proxy_url("https://[::1]:8443", out) &&
              out == "https://[::1]:8443",
          "an IPv6 proxy keeps its brackets");
    check(!chast::parse_proxy_url("127.0.0.1:10808", out),
          "a proxy needs an explicit scheme");
    check(!chast::parse_proxy_url("ftp://127.0.0.1:21", out), "an unknown proxy scheme is rejected");
    check(!chast::parse_proxy_url("socks5://127.0.0.1", out), "a proxy needs a port");
    check(!chast::parse_proxy_url("socks5://127.0.0.1:0", out), "a zero proxy port is rejected");
    check(!chast::parse_proxy_url("socks5://127.0.0.1:1080/path", out),
          "a proxy path is rejected");

    check(chast::valid_server_key("") && chast::valid_server_key("dev secret"),
          "optional server keys accept printable text");
    check(!chast::valid_server_key(std::string(300, 's')), "an oversized server key is rejected");
    check(!chast::valid_server_key("bad\nkey"), "a server key cannot span lines");

    check(chast::parse_tunnel_id("devbox-1", out) && out == "devbox-1",
          "a device id accepts letters, digits and separators");
    check(!chast::parse_tunnel_id("bad id", out), "a device id rejects spaces");
    check(!chast::parse_tunnel_id("-leading", out), "a device id starts alphanumeric");
    check(!chast::parse_tunnel_id("dot.", out), "a device id ends alphanumeric");
    check(!chast::parse_tunnel_id(std::string(65, 'a'), out), "a device id is at most 64 bytes");

    check(chast::valid_tunnel_key("host-secret") && chast::valid_tunnel_key("two words"),
          "device keys accept printable text");
    check(!chast::valid_tunnel_key("short"), "a device key needs eight characters");
    check(!chast::valid_tunnel_key("bad\"key"), "a device key cannot contain a quote");

    check(chast::parse_tunnel_listen("0.0.0.0:14434", out) && out == "0.0.0.0:14434",
          "an IPv4 tunnel listener parses");
    check(chast::parse_tunnel_listen("localhost:014434", out) && out == "localhost:14434",
          "the port is normalized");
    check(chast::parse_tunnel_listen("[::]:14434", out) && out == "[::]:14434",
          "an IPv6 tunnel listener keeps its brackets");
    check(!chast::parse_tunnel_listen("127.0.0.1", out), "a listener needs a port");
    check(!chast::parse_tunnel_listen("127.0.0.1:0", out), "the port cannot be zero");
    check(!chast::parse_tunnel_listen("::1:14434", out),
          "an unbracketed IPv6 listener is rejected");

    uint16_t port = 0;
    check(chast::tunnel_listen_port("0.0.0.0:14434", port) && port == 14434,
          "the firewall port is read back from the listener");
    check(!chast::tunnel_listen_port("broken", port), "a broken listener has no port");
}

void test_generated_tunnel_id() {
    const std::string id = chast::generate_tunnel_id();
    std::string normalized;
    check(!id.empty() && id.size() <= 40, "a generated device id fits the limit");
    check(chast::parse_tunnel_id(id, normalized) && normalized == id,
          "a generated device id passes the parser");
    check(chast::generate_tunnel_id() == id, "the generated device id is stable");
}

void test_machine_paths() {
    const std::string machine_dir = chast::machine_settings_directory();
    const std::string machine_path = chast::machine_settings_path();
    check(!machine_dir.empty(), "ProgramData resolves");
    check(machine_dir != chast::host_settings_directory(),
          "machine and per-user settings are separate");
    check(machine_dir.size() > 6 &&
              machine_dir.compare(machine_dir.size() - 6, 6, "\\chast") == 0,
          "machine settings live in a chast folder");
    check(machine_path == machine_dir + "\\host.ini", "the machine settings file is host.ini");

    wchar_t program_data[MAX_PATH]{};
    const DWORD length = GetEnvironmentVariableW(L"ProgramData", program_data, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
        const std::wstring expected =
            (std::filesystem::path(std::wstring(program_data, length)) / L"chast").wstring();
        check(_wcsicmp(widen_utf8(machine_dir).c_str(), expected.c_str()) == 0,
              "machine settings follow %ProgramData%");
    } else {
        check(false, "ProgramData is available in the environment");
    }
}

void test_portable_path() {
    const std::string path = chast::portable_settings_path("C:\\Tools\\chast\\chast-host.exe");
    check(!path.empty(), "portable mode finds a settings path");
    check(path == "C:\\Tools\\chast\\chast-portable\\host.ini",
          "portable settings sit beside the executable");
    check(chast::portable_settings_path("").empty(),
          "portable mode reports an unresolvable executable");
    check(chast::portable_settings_path("chast-host.exe").empty(),
          "portable mode needs a directory to place the settings in");
}

void test_identity_defaults() {
    chast::QuicServerConfig quic;
    check(quic.identity_scope == chast::IdentityScope::CurrentUser,
          "QUIC keeps the per-user identity by default");
    chast::HostServerConfig host;
    check(host.identity_scope == chast::IdentityScope::CurrentUser,
          "the host keeps the per-user identity by default");
    check(host.max_consecutive_failures == 5,
          "the interactive host stops after five consecutive failures");
}

void test_audit_spool(const std::filesystem::path& dir) {
    const std::filesystem::path folder = dir / L"audit";
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    const std::string settings_path = (folder / L"host.ini").string();
    const std::string derived = (folder / L"host.audit.jsonl").string();
    check(chast::audit_spool_path_for(settings_path) == derived,
          "the spool sits next to the settings file");
    check(chast::audit_spool_path_for("").empty(), "an empty settings path has no spool");

    const std::string policy_path = (folder / L"host.policy.json").string();
    check(chast::policy_state_path_for(settings_path) == policy_path,
          "the policy cache sits next to the settings file");
    check(chast::policy_state_path_for("").empty(), "an empty settings path has no policy cache");
    const std::string ack_path = (folder / L"host.policy-ack.json").string();
    check(chast::policy_ack_path_for(settings_path) == ack_path,
          "the policy acknowledgement sits next to the settings file");
    check(chast::policy_ack_path_for("").empty(),
          "an empty settings path has no policy acknowledgement");
    const std::string receipt_spool = (folder / L"host.control-role-receipts").string();
    check(chast::control_role_receipt_spool_path_for(settings_path) == receipt_spool,
          "control-role receipts use a distinct spool directory beside machine settings");
    check(chast::control_role_receipt_spool_path_for("").empty(),
          "an empty settings path has no control-role receipt spool");
    const std::string wallpaper_path = (folder / L"host.wallpaper").string();
    check(chast::wallpaper_state_path_for(settings_path) == wallpaper_path,
          "the wallpaper backup sits next to the settings file");
    check(chast::wallpaper_state_path_for("").empty(),
          "an empty settings path has no wallpaper backup");

    const chast::HostSettingsLoad loaded = chast::load_host_settings(settings_path);
    check(loaded.settings.audit_spool == derived, "loading derives the spool path");
    check(loaded.settings.policy_state == policy_path, "loading derives the policy cache path");
    check(loaded.settings.policy_ack == ack_path, "loading derives the acknowledgement path");
    check(loaded.settings.control_role_receipt_spool == receipt_spool,
          "loading derives the control-role receipt spool path");
    check(loaded.settings.wallpaper_state == wallpaper_path,
          "loading derives the wallpaper backup path");

    chast::HostSettings settings = loaded.settings;
    settings.audit_spool = (folder / L"custom-audit.jsonl").string();
    std::string error;
    check(chast::save_host_settings(settings_path, settings, &error),
          "settings with a custom spool save");
    check(chast::load_host_settings(settings_path).settings.audit_spool == settings.audit_spool,
          "a custom spool path round-trips");
    // The derived default must not be pinned into the file.
    write_text(folder / L"plain.ini", "port=4433\n");
    const chast::HostSettingsLoad plain = chast::load_host_settings((folder / L"plain.ini").string());
    check(chast::save_host_settings((folder / L"plain.ini").string(), plain.settings, &error),
          "a settings file with the derived spool saves");
    std::ifstream saved(folder / L"plain.ini", std::ios::binary);
    const std::string saved_text((std::istreambuf_iterator<char>(saved)),
                                 std::istreambuf_iterator<char>());
    check(saved_text.find("audit_spool=") == std::string::npos,
          "the derived spool stays out of the settings file");

    const std::string spool = (folder / L"events.jsonl").string();
    chast::AuditSessionRecord session;
    session.audit_ref = "00112233aabbccdd";
    session.started_at_ms = 1700000000000;
    session.ended_at_ms = 1700000005000;
    session.success = false;
    session.detail = "the \"viewer\" left";
    check(chast::append_audit_session(spool, session, &error),
          "a session record is appended to the spool");

    chast::AuditFileRecord file;
    file.audit_ref = "00112233aabbccdd";
    file.direction = "upload";
    file.name = "报告\nb.txt";
    file.size = 42;
    file.occurred_at_ms = 1700000004000;
    check(chast::append_audit_file(spool, file, &error), "a file record is appended");

    chast::AuditDenialRecord denial;
    denial.address = "203.0.113.9:5000";
    denial.code = 9;
    denial.occurred_at_ms = 1700000006000;
    denial.detail = "this address is not on the host's allow list";
    check(chast::append_audit_denial(spool, denial, &error), "a denial record is appended");

    std::ifstream in(folder / L"events.jsonl", std::ios::binary);
    std::string first;
    std::string second;
    std::string third;
    check(static_cast<bool>(std::getline(in, first)) && static_cast<bool>(std::getline(in, second)) &&
              static_cast<bool>(std::getline(in, third)),
          "all three spool lines are readable");
    check(first ==
              R"({"kind":"session","audit_ref":"00112233aabbccdd","viewer_ref_absent":false,"started_at_ms":1700000000000,"ended_at_ms":1700000005000,"success":false,"detail":"the \"viewer\" left"})",
          "the session line matches the agent's JSON shape");
    check(second ==
              R"({"kind":"file","audit_ref":"00112233aabbccdd","viewer_ref_absent":false,"direction":"upload","name":"报告\nb.txt","size":42,"occurred_at_ms":1700000004000,"success":true,"detail":""})",
          "the file line escapes the name and carries the size");
    check(third ==
              R"({"kind":"denial","address":"203.0.113.9:5000","denial":9,"occurred_at_ms":1700000006000,"detail":"this address is not on the host's allow list"})",
          "the denial line carries the address, code and reason");

    // A spool nobody consumes must stay bounded: an append past the cap
    // rotates the full file to .1 and starts a fresh active file.
    const std::string rotating = (folder / L"rotating.jsonl").string();
    chast::AuditSessionRecord large = session;
    large.detail.assign(5 * 1024 * 1024, 'x');
    check(chast::append_audit_session(rotating, large, &error),
          "a record larger than the cap is appended");
    check(chast::append_audit_session(rotating, session, &error),
          "the next append rotates the spool");
    check(std::filesystem::exists(folder / L"rotating.jsonl.1"),
          "the full spool is kept as .1");
    std::ifstream rotated(folder / L"rotating.jsonl", std::ios::binary);
    std::string rotated_line;
    check(static_cast<bool>(std::getline(rotated, rotated_line)) &&
              rotated_line.rfind("{\"kind\":\"session\"", 0) == 0,
          "the fresh spool starts with the new record");

    chast::AuditSessionRecord missing;
    check(!chast::append_audit_session(spool, missing, &error),
          "a record without a viewer reference is refused");
}

void test_idle_timeout_settings(const std::filesystem::path& dir) {
    const std::filesystem::path path = dir / "idle.ini";
    write_text(path, "auto_disconnect_minutes=10080\n");
    const chast::HostSettingsLoad max = chast::load_host_settings(path.string());
    check(max.warning.empty() && max.settings.auto_disconnect_minutes == 10080,
          "a week is accepted as an idle timeout");

    write_text(path, "auto_disconnect_minutes=30\n");
    const chast::HostSettingsLoad thirty = chast::load_host_settings(path.string());
    check(thirty.warning.empty() && thirty.settings.auto_disconnect_minutes == 30,
          "a half-hour idle timeout is read back");

    write_text(path, "auto_disconnect_minutes=soon\n");
    const chast::HostSettingsLoad bad = chast::load_host_settings(path.string());
    check(bad.settings.auto_disconnect_minutes == 0 &&
              bad.warning.find("auto_disconnect_minutes") != std::string::npos,
          "a non-numeric idle timeout is reported and stays off");

    chast::HostSettings settings;
    settings.auto_disconnect_minutes = 45;
    std::string error;
    check(chast::save_host_settings(path.string(), settings, &error),
          "an idle timeout saves");
    check(chast::load_host_settings(path.string()).settings.auto_disconnect_minutes == 45,
          "a saved idle timeout survives a reload");
}

void test_trusted_device_lifetime_settings(const std::filesystem::path& dir) {
    const std::filesystem::path path = dir / "trust-days.ini";
    check(chast::HostSettings{}.trusted_device_days == 90,
          "a trusted device lasts 90 days by default");

    write_text(path, "trusted_device_days=0\n");
    const chast::HostSettingsLoad never = chast::load_host_settings(path.string());
    check(never.warning.empty() && never.settings.trusted_device_days == 0,
          "zero days keeps trusted devices forever");

    write_text(path, "trusted_device_days=7\n");
    const chast::HostSettingsLoad week = chast::load_host_settings(path.string());
    check(week.warning.empty() && week.settings.trusted_device_days == 7,
          "a short trusted-device lifetime is read back");

    write_text(path, "trusted_device_days=3651\n");
    const chast::HostSettingsLoad too_long = chast::load_host_settings(path.string());
    check(too_long.settings.trusted_device_days == 90 &&
              too_long.warning.find("trusted_device_days") != std::string::npos,
          "a lifetime beyond ten years is reported and the default kept");

    write_text(path, "trusted_device_days=soon\n");
    const chast::HostSettingsLoad bad = chast::load_host_settings(path.string());
    check(bad.settings.trusted_device_days == 90 &&
              bad.warning.find("trusted_device_days") != std::string::npos,
          "a non-numeric lifetime is reported and the default kept");

    chast::HostSettings settings;
    settings.trusted_device_days = 0;
    std::string error;
    check(chast::save_host_settings(path.string(), settings, &error),
          "a trusted-device lifetime saves");
    check(chast::load_host_settings(path.string()).settings.trusted_device_days == 0,
          "a saved trusted-device lifetime survives a reload");
}

void test_windows_session_selection() {
    using namespace chast::host;
    std::vector<WindowsSession> sessions{{5, 105, "rdp-b"}, {3, 103, "rdp-a"}};
    WindowsSessionTarget selected;
    check(choose_windows_session(sessions, UINT32_MAX, 0, selected).id == 3,
          "RDP-only host starts in an active user session without a physical console");
    check(choose_windows_session(sessions, UINT32_MAX, 5, selected).id == 5,
          "an existing RDP worker survives enumeration reordering and another user logging in");
    sessions.push_back({1, 101, "console"});
    check(choose_windows_session(sessions, 1, 5, selected).id == 1,
          "an active console takes automatic priority");
    selected = {5, 105};
    check(choose_windows_session(sessions, 1, 3, selected).id == 5,
          "explicit selection outranks the console while that logon remains active");
    sessions[0].logon_id = 205;
    check(choose_windows_session(sessions, 1, 5, selected).id == 1 && selected.id == 0,
          "reused Windows session IDs cannot inherit the previous user's explicit selection");
    sessions.erase(sessions.begin() + 2);
    selected = {1, 101};
    const auto replacement = choose_windows_session(sessions, 1, 5, selected);
    check(replacement.id == 5 && replacement.logon_id == 205 && !selected.id,
          "lost console selection falls back to RDP with the new logon identity for worker replacement");
    sessions = {{0, 100, "system"}, {UINT32_MAX, 102, "invalid"}, {1, 0, "unknown"}, {2, 104, ""}};
    check(!choose_windows_session(sessions, 1, 2, selected).id,
          "no worker starts for system, invalid, unknown-identity or logged-out sessions");
    SessionSwitchRequest request;
    check(parse_session_switch(" \r\n1:101:42:18446744073709551614\t", request) && request.session_id == 42 &&
              request.worker_pid == 101 && request.logon_id == UINT64_MAX - 1,
          "session switch retains the worker and full-width target logon identity");
    bool rejected = true;
    for (const auto* invalid : {"42", "2:101:42:103", "1:0:42:103", "1:101:0:103", "1:101:4294967295:103",
            "1:101:4294967297:103", "1:101:42:18446744073709551617", "1:101:4 2:103", "1:101:42:103x", ""})
        rejected &= !parse_session_switch(invalid, request) && request.session_id == 42 && request.logon_id == UINT64_MAX - 1;
    check(rejected, "legacy, overflow, reserved and malformed switch requests are rejected atomically");
}

void test_service_settings_merge() {
    using chast::host::merge_service_settings;
    using chast::host::ServiceSettingsPage;
    chast::HostSettings original;
    original.password_hash = "original-password-hash";
    original.access_token = "original-token";
    chast::TrustedDevice kept, revoked, admitted;
    kept.public_key = {1}; kept.last_seen_unix_seconds = 10;
    revoked.public_key = {2}; admitted.public_key = {3};
    original.trusted_devices = {kept, revoked};
    auto edited = original;
    edited.allow_clipboard = false;
    edited.clipboard_direction = chast::ClipboardDirection::HostToViewer;
    edited.record_incoming = true;
    edited.record_directory = "D:\\host-recordings";
    edited.file_share_roots = {"C:\\", "D:\\共享 资料"};
    edited.trusted_devices = {kept};
    auto current = original;
    current.access_token = "rotated-token";
    current.tunnel_id = "new-device-id";
    current.trusted_devices[0].last_seen_unix_seconds = 20;
    current.trusted_devices.push_back(admitted);
    chast::HostSettings merged;
    std::string error;
    check(merge_service_settings(original, edited, current, ServiceSettingsPage::Security, merged, &error) &&
              !merged.allow_clipboard && merged.clipboard_direction == chast::ClipboardDirection::HostToViewer &&
              merged.record_incoming && merged.record_directory == edited.record_directory &&
              merged.file_share_roots == edited.file_share_roots &&
              merged.access_token == current.access_token && merged.tunnel_id == current.tunnel_id &&
              merged.trusted_devices.size() == 2 && merged.trusted_devices[0].last_seen_unix_seconds == 20 &&
              merged.trusted_devices[1].public_key == admitted.public_key,
          "service edits preserve rotated tokens, identity, fresh trust and timestamps while applying revocations");

    edited.auto_disconnect_minutes = 20;
    edited.keep_awake = false;
    current.auto_disconnect_minutes = 30;
    const auto unchanged = merged;
    check(!merge_service_settings(original, edited, current, ServiceSettingsPage::Security, merged, &error) &&
              same(merged, unchanged) && error.find("auto_disconnect_minutes") != std::string::npos,
          "concurrent same-field edits report a conflict without partial output");
    current.auto_disconnect_minutes = 20;
    check(merge_service_settings(original, edited, current, ServiceSettingsPage::Security, merged, &error) && !merged.keep_awake,
          "identical simultaneous edits are compatible");
    edited.password_hash = "new-password-hash";
    check(merge_service_settings(original, edited, current, ServiceSettingsPage::Security, merged, &error) &&
              merged.trusted_devices.empty(), "changing the service password clears all trust including newly admitted devices");

    edited = original;
    edited.proxy = "socks5://127.0.0.1:10808";
    edited.tls_ca = "D:\\certs\\private-ca.pem";
    current.allow_input = false;
    current.password_hash = "externally-changed-password";
    check(merge_service_settings(original, edited, current, ServiceSettingsPage::Connection, merged, &error) &&
              merged.proxy == edited.proxy && merged.tls_ca == edited.tls_ca &&
              !merged.allow_input && merged.password_hash == current.password_hash &&
              merged.access_token == current.access_token && same_devices(merged.trusted_devices, current.trusted_devices),
          "connection settings preserve concurrent security changes");

    edited = original;
    edited.auth_mode = chast::HostAuthMode::Password;
    edited.password_hash.clear();
    check(!merge_service_settings(original, edited, original, ServiceSettingsPage::Security, merged, &error),
          "password-only service settings cannot be saved without a permanent password");
    edited.auth_mode = chast::HostAuthMode::Click;
    check(merge_service_settings(original, edited, original, ServiceSettingsPage::Security, merged, &error) &&
              merged.require_approval, "Click service mode remains available without a password");
}

void test_managed_policy_ack(const std::filesystem::path& dir) {
    const std::filesystem::path folder = dir / L"policy-ack";
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    const std::string settings_path = (folder / L"host.ini").string();
    const std::string state_path = chast::policy_state_path_for(settings_path);
    const std::string ack_path = chast::policy_ack_path_for(settings_path);

    write_text(folder / L"host.policy.json",
               "{\n  \"managed\": true,\n  \"mode\": \"restricted\",\n"
               "  \"permission_ceiling\": 15,\n  \"policy_version\": 3,\n"
               "  \"updated_at_ms\": 1000\n}\n");
    chast::ManagedPolicyState state = chast::read_managed_policy_state(state_path);
    check(state.readable && state.managed, "a managed marker is readable");
    check(state.mode == "restricted" && state.policy_version == 3 &&
              state.permission_ceiling == 15 && state.updated_at_ms == 1000,
          "the marker keeps its mode, version, ceiling and update time");

    std::string error;
    check(!chast::write_managed_policy_ack(ack_path, state_path, "restricted", 2, 15, 1000,
                                           &error),
          "a mismatched version is not acknowledged");
    check(!error.empty(), "the refusal explains itself");
    check(!std::filesystem::exists(ack_path), "a refused acknowledgement writes nothing");
    check(!chast::write_managed_policy_ack(ack_path, state_path, "restricted", 3, 7, 1000,
                                           &error),
          "a mismatched permission ceiling is not acknowledged");

    check(chast::write_managed_policy_ack(ack_path, state_path, "restricted", 3, 15, 1000,
                                          &error),
          "the applied version is acknowledged");
    std::ifstream in(ack_path, std::ios::binary);
    const std::string ack((std::istreambuf_iterator<char>(in)),
                          std::istreambuf_iterator<char>());
    check(ack.find("\"policy_version\": 3") != std::string::npos,
          "the acknowledgement records the version");
    check(ack.find("\"mode\": \"restricted\"") != std::string::npos,
          "the acknowledgement records the mode");
    check(ack.find("\"permission_ceiling\": 15") != std::string::npos,
          "the acknowledgement records the permission ceiling");
    check(ack.find("\"updated_at_ms\": 1000") != std::string::npos,
          "the acknowledgement records the policy update time");
    check(ack.find("\"applied\": true") != std::string::npos,
          "the acknowledgement records success");
    check(ack.find("\"detail\": \"managed policy applied: new sessions require a valid access ticket\"") !=
              std::string::npos,
          "the acknowledgement reports current ticket enforcement");
    check(ack.find("not implemented") == std::string::npos &&
              ack.find("(v62)") == std::string::npos,
          "the acknowledgement does not claim that access tickets are unimplemented");

    write_text(folder / L"host.policy.json", "{\"managed\":false}");
    check(!chast::write_managed_policy_ack(ack_path, state_path, "restricted", 3, 15, 1000,
                                           &error),
          "an unmanaged marker is not acknowledged");

    write_text(folder / L"host.policy.json",
               "{\"managed\":true,\"mode\":\"restricted\",\"policy_version\":3");
    check(!chast::read_managed_policy_state(state_path).readable,
          "an incomplete managed marker is unreadable");
    write_text(folder / L"host.policy.json", "{\"managed\":true,\"mode\":\"restricted\"}");
    check(!chast::read_managed_policy_state(state_path).readable,
          "a managed marker without a version is unreadable");
}

// Replaces `to` with `from` using POSIX rename semantics, which succeed while
// other handles to `to` are open as long as they all share delete access.
bool posix_replace(const std::filesystem::path& from, const std::filesystem::path& to) {
    HANDLE file = CreateFileW(from.c_str(), DELETE | SYNCHRONIZE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const std::wstring name = to.wstring();
    struct RenameInfoEx {
        DWORD flags;
        HANDLE root;
        DWORD length;
        WCHAR name[1];
    };
    std::vector<uint8_t> buffer(sizeof(RenameInfoEx) + name.size() * sizeof(WCHAR));
    auto* info = reinterpret_cast<RenameInfoEx*>(buffer.data());
    constexpr DWORD kReplaceIfExists = 0x1;  // FILE_RENAME_FLAG_REPLACE_IF_EXISTS
    constexpr DWORD kPosixSemantics = 0x2;   // FILE_RENAME_FLAG_POSIX_SEMANTICS
    info->flags = kReplaceIfExists | kPosixSemantics;
    info->root = nullptr;
    info->length = static_cast<DWORD>(name.size() * sizeof(WCHAR));
    std::memcpy(info->name, name.c_str(), (name.size() + 1) * sizeof(WCHAR));
    constexpr auto kFileRenameInfoEx = static_cast<FILE_INFO_BY_HANDLE_CLASS>(22);
    const BOOL ok = SetFileInformationByHandle(file, kFileRenameInfoEx, info,
                                               static_cast<DWORD>(buffer.size()));
    const DWORD code = GetLastError();
    CloseHandle(file);
    SetLastError(code);
    return ok != FALSE;
}

// The agent replaces the managed policy state and its `.control-policy`
// journal with a temp file and an atomic rename while the host keeps reading
// them for every admission. The host's reads must never make a POSIX-semantics
// replace fail (a std::ifstream reader, which denies delete sharing, does),
// and must always see either the old or the new complete file. A plain
// MoveFileEx replace, which Go's os.Rename uses, still fails while any handle
// to the target is open, however it is shared; that writer has to retry or
// replace with POSIX semantics.
void test_managed_policy_atomic_replace(const std::filesystem::path& dir) {
    const std::filesystem::path folder = dir / L"policy-replace";
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    const std::filesystem::path target = folder / L"host.policy.json.control-policy";
    const std::filesystem::path temp = folder / L"host.policy.json.control-policy.tmp";
    const auto body = [](int version) {
        return "{\"managed\":true,\"mode\":\"restricted\",\"policy_version\":" +
               std::to_string(version) + ",\"control_policy\":\"" + std::string(4096, 'A') + "\"}";
    };
    write_text(target, body(1));
    std::atomic<bool> done{false};
    std::atomic<unsigned> reads{0};
    std::atomic<unsigned> bad_reads{0};
    std::thread reader([&] {
        while (!done.load()) {
            const chast::ManagedPolicyState state =
                chast::read_managed_policy_state(narrow_utf8(target.wstring()));
            ++reads;
            if (!state.readable || !state.managed) ++bad_reads;
        }
    });
    unsigned rename_failures = 0;
    DWORD last_error = ERROR_SUCCESS;
    int last_version = 1;
    for (int version = 2; version < 300; ++version) {
        write_text(temp, body(version));
        if (!posix_replace(temp, target)) {
            ++rename_failures;
            last_error = GetLastError();
            std::filesystem::remove(temp, ec);
        } else {
            last_version = version;
        }
    }
    done = true;
    reader.join();
    if (rename_failures != 0)
        std::printf("     %u rename failures, last error %lu\n", rename_failures, last_error);
    check(rename_failures == 0, "reading the policy state never blocks the agent's atomic replace");
    check(reads.load() > 0 && bad_reads.load() == 0,
          "a concurrent reader always sees a complete old or new policy state");
    const chast::ManagedPolicyState final_state =
        chast::read_managed_policy_state(narrow_utf8(target.wstring()));
    check(final_state.readable && final_state.policy_version == static_cast<uint32_t>(last_version),
          "the last replacement is what the host reads afterwards");
}

void test_unicode_path(const std::filesystem::path& dir) {
    // Windows profiles are often non-ASCII; the config path goes through
    // UTF-8, so a Chinese folder name has to survive both directions.
    const std::filesystem::path folder = dir / L"主机设置";
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    const std::string path = (folder / L"host.ini").string();
    chast::HostSettings settings;
    settings.port = 5000;
    settings.access_token = "ABC234XY";
    std::string error;
    check(chast::save_host_settings(path, settings, &error), "a non-ASCII path saves");
    const chast::HostSettingsLoad loaded = chast::load_host_settings(path);
    check(loaded.existed && loaded.settings.port == 5000 && loaded.warning.empty(),
          "a non-ASCII path loads back");
}

void test_memory_snapshot(const std::filesystem::path& dir) {
    const std::string path = (dir / "handoff.ini").string();
    chast::HostSettings settings;
    settings.access_token = "ABCDEFGH";
    settings.password_hash =
        "pbkdf2-sha256$210000$00112233445566778899aabbccddeeff$"
        "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
    settings.tunnel_id = "original-host";
    settings.tunnel_key = "original-key";
    settings.audit_spool = chast::audit_spool_path_for(path);
    std::string contents, error;
    check(chast::serialize_host_settings(path, settings, contents, &error), "serialize settings without a handoff file");
    const auto loaded = chast::parse_host_settings(contents, path);
    check(loaded.warning.empty() && loaded.settings.access_token == settings.access_token &&
          loaded.settings.password_hash == settings.password_hash && loaded.settings.tunnel_id == settings.tunnel_id &&
          loaded.settings.tunnel_key == settings.tunnel_key && loaded.settings.audit_spool == settings.audit_spool,
          "memory handoff retains credentials, device registration, and original path defaults");
    check(!std::filesystem::exists(path), "memory snapshot does not write secrets to disk");
}

void test_managed_default_preferences() {
    using chast::HostPreference;
    std::string text, error;
    chast::HostSettings fresh;
    fresh.access_token = "rotated-token";
    check(chast::serialize_host_settings("host.ini", fresh, text, &error),
          "a routine identity save serializes fresh settings");
    auto loaded = chast::parse_host_settings(text, "host.ini");
    check(loaded.warning.empty() && loaded.settings.explicit_preferences == 0,
          "routine saves do not turn built-in defaults into local choices");
    check(text.find("keep_awake=") == std::string::npos &&
          text.find("max_viewers=") == std::string::npos,
          "inherited managed preferences stay absent from the file");

    const auto legacy = chast::parse_host_settings(
        "keep_awake=1\ncarrier=1\nmax_viewers=2\nauto_disconnect_minutes=0\n"
        "lock_after_session_end=0\nlan_discovery=1\n", "host.ini");
    check(legacy.warning.empty() && legacy.settings.explicit_preferences == 63,
          "legacy values conservatively keep their local intent, even at defaults");
    check(chast::serialize_host_settings("host.ini", legacy.settings, text, &error) &&
          chast::parse_host_settings(text, "host.ini").settings.explicit_preferences == 63,
          "explicit built-in values survive serialization and process handoff");

    fresh.keep_awake = false;
    check(chast::host_preference_is_explicit(fresh, HostPreference::KeepAwake),
          "a programmatically configured non-default is a local choice");
    chast::mark_host_preference(fresh, HostPreference::KeepAwake);
    fresh.keep_awake = true;
    check(chast::serialize_host_settings("host.ini", fresh, text, &error),
          "a deliberate reset to the built-in value serializes");
    loaded = chast::parse_host_settings(text, "host.ini");
    check(loaded.settings.keep_awake &&
          chast::host_preference_is_explicit(loaded.settings, HostPreference::KeepAwake) &&
          !chast::host_preference_is_explicit(loaded.settings, HostPreference::Carrier),
          "a reset remains explicit without marking unrelated settings");

    const auto invalid = chast::parse_host_settings(
        "keep_awake=invalid\nmax_viewers=99\nlan_discovery=invalid\n", "host.ini");
    check(!invalid.warning.empty() && invalid.settings.explicit_preferences == 0 &&
          invalid.settings.lan_discovery,
          "invalid preferences warn without creating explicit choices");
    const auto discovery = chast::parse_host_settings("lan_discovery=0\n", "host.ini");
    check(discovery.warning.empty() && !discovery.settings.lan_discovery &&
          chast::host_preference_is_explicit(discovery.settings, HostPreference::LanDiscovery),
          "the responding host can persistently disable LAN discovery");

    auto original = chast::parse_host_settings("keep_awake=0\n", "host.ini").settings;
    auto edited = original;
    edited.keep_awake = true;
    chast::HostSettings merged;
    check(chast::host::merge_service_settings(original, edited, original,
              chast::host::ServiceSettingsPage::Security, merged, &error) &&
          chast::serialize_host_settings("host.ini", merged, text, &error) &&
          chast::host_preference_is_explicit(
              chast::parse_host_settings(text, "host.ini").settings, HostPreference::KeepAwake),
          "the service editor retains an explicit reset to the built-in value");
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::filesystem::path dir = temp_dir();
    test_round_trip(dir);
    test_missing_file(dir);
    test_native_file_transfer_acceptance_settings(dir);
    test_invalid_values(dir);
    test_file_share_roots(dir);
    test_audio_settings(dir);
    test_recording_upload_settings(dir);
    test_tls_ca_settings(dir);
    test_wallpaper_state(dir);
    test_idle_timeout_settings(dir);
    test_trusted_device_lifetime_settings(dir);
    test_virtual_display_settings(dir);
    test_tokens();
    test_security_migration(dir);
    test_totp_storage();
    test_codec_names();
    test_service_parsers();
    test_generated_tunnel_id();
    test_machine_paths();
    test_portable_path();
    test_identity_defaults();
    test_audit_spool(dir);
    test_managed_policy_ack(dir);
    test_managed_policy_atomic_replace(dir);
    test_unicode_path(dir);
    test_memory_snapshot(dir);
    test_managed_default_preferences();
    test_service_settings_merge();
    test_windows_session_selection();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    if (failures != 0) {
        std::printf("host settings checks FAILED (%d)\n", failures);
        return 1;
    }
    std::printf("host settings checks passed\n");
    return 0;
}
