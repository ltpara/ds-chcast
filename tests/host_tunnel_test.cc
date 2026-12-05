// Checks for the tray's tunnel child process: JSON events, argument quoting,
// settings validation and the process lifecycle. The lifecycle test re-launches
// this executable as a fake agent, so no network or Go toolchain is needed.

#include <windows.h>
#include <shellapi.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include "chast/host_settings.h"
#include "tunnel.h"

namespace {

int failures = 0;

void check(bool condition, const char* what) {
    std::printf("%s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

void check_text(const std::string& text, const std::string& wanted, const char* what) {
    check(text == wanted, what);
    if (text != wanted) {
        std::printf("     got  %s\n     want %s\n", text.c_str(), wanted.c_str());
    }
}

bool contains(const std::wstring& text, const std::wstring& part) {
    return text.find(part) != std::wstring::npos;
}

std::string utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(),
                        size, nullptr, nullptr);
    return result;
}

std::wstring environment(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed <= 1) return {};
    std::wstring value(needed, L'\0');
    const DWORD length = GetEnvironmentVariableW(name, value.data(), needed);
    if (length == 0 || length >= needed) return {};
    value.resize(length);
    return value;
}

std::string environment_utf8(const wchar_t* name) {
    return utf8(environment(name));
}

std::wstring own_executable() {
    wchar_t buffer[32768]{};
    const DWORD length =
        GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    return std::wstring(buffer, length);
}

void test_json_field() {
    const std::string json =
        R"({"event":"ready","listen":"0.0.0.0:14434","host":"devbox","punch":"1.2.3.4:9"})";
    check_text(chast::host::json_string_field(json, "event"), "ready", "a string field is read");
    check_text(chast::host::json_string_field(json, "listen"), "0.0.0.0:14434",
               "an address field is read");
    check_text(chast::host::json_string_field(json, "missing"), "", "a missing field is empty");
    check_text(chast::host::json_string_field("{\"event\":7}", "event"), "",
               "a non-string field is empty");
    check_text(chast::host::json_string_field("{}", "event"), "", "an empty object has no fields");
    check_text(chast::host::json_string_field(R"({"event":"a\"b\\c"})", "event"),
               "a\"b\\c", "quotes and backslashes are unescaped");
    check_text(chast::host::json_string_field(R"({"host":"\u4e2d\u6587"})", "host"),
               "\xE4\xB8\xAD\xE6\x96\x87", "unicode escapes become UTF-8");
    std::string object;
    check(chast::host::json_object_field(
              R"({"event":"ready","device_policy":{"mode":"restricted","policy_version":3}})",
              "device_policy", object),
          "a nested policy object is read");
    check_text(chast::host::json_string_field(object, "mode"), "restricted",
               "the nested mode is read");
    check(chast::host::json_integer_field(object, "policy_version") == 3,
          "the nested version is read");
    check(!chast::host::json_object_field(R"({"device_policy":null})", "device_policy", object),
          "a null policy is not an object");
    check(chast::host::json_integer_field(R"({"policy_version":"3"})", "policy_version") == -1,
          "a quoted number is not an integer");
    check(chast::host::json_object_field(R"({"a":"}","o":{"x":1}})", "o", object) &&
              object == R"({"x":1})",
          "a brace inside a string does not end the object");
}

void test_event_parse() {
    chast::host::TunnelEvent event;
    check(!chast::host::parse_tunnel_event("chast-tunnel: registering", event),
          "a log line is not an event");
    check(!chast::host::parse_tunnel_event("{\"event\":\"shutdown\"}", event),
          "an unknown event is ignored");
    check(!chast::host::parse_tunnel_event("{\"listen\":\"x\"}", event),
          "an object without an event is ignored");
    check(chast::host::parse_tunnel_event(
              " {\"event\":\"ready\",\"listen\":\"0.0.0.0:14434\",\"host\":\"devbox\","
              "\"punch\":\"1.2.3.4:9\",\"relay\":\"5.6.7.8:9\","
              "\"migrated_from\":\"oldbox\"}",
              event),
          "a ready event parses with leading whitespace");
    check_text(event.event, "ready", "the event name is kept");
    check_text(event.listen, "0.0.0.0:14434", "the ready listen address is kept");
    check_text(event.host, "devbox", "the ready device id is kept");
    check_text(event.punch, "1.2.3.4:9", "the ready punch address is kept");
    check_text(event.relay, "5.6.7.8:9", "the ready relay address is kept");
    check_text(event.migrated_from, "oldbox", "the migrated-from id is kept");
    check(chast::host::parse_tunnel_event(
              R"({"event":"viewer","path":"relay","remote":"5.6.7.8:9"})", event),
          "a viewer event parses");
    check_text(event.path, "relay", "the viewer path is kept");
    check_text(event.remote, "5.6.7.8:9", "the viewer remote address is kept");
    check(chast::host::parse_tunnel_event(R"({"event":"relay","relay":"9.9.9.9:9"})", event),
          "a relay event parses");
    check_text(event.relay, "9.9.9.9:9", "a refreshed relay address is kept");
    check(!event.has_policy, "an unmanaged event carries no policy");

    check(chast::host::parse_tunnel_event(
              R"({"event":"ready","host":"devbox","device_policy":{"mode":"restricted",)"
              R"("permission_ceiling":15,"policy_version":4,"updated_at_ms":123}})",
              event),
          "a ready event with a managed policy parses");
    check(event.has_policy, "the managed policy is flagged");
    check_text(event.policy.mode, "restricted", "the policy mode is kept");
    check(event.policy.permission_ceiling == 15, "the permission ceiling is kept");
    check(event.policy.policy_version == 4, "the policy version is kept");
    check(event.policy.updated_at_ms == 123, "the policy update time is kept");

    check(chast::host::parse_tunnel_event(
              R"({"event":"ready","device_policy":{"mode":"open","permission_ceiling":"15",)"
              R"("policy_version":5}})",
              event),
          "a managed policy with a malformed ceiling still parses");
    check(event.has_policy && event.policy.permission_ceiling == 0,
          "a malformed ceiling falls back to zero");

    check(chast::host::parse_tunnel_event(R"({"event":"ready","device_policy":null})", event),
          "a null policy keeps the event usable");
    check(!event.has_policy, "a null policy means unmanaged");

    check(chast::host::parse_tunnel_event(
              R"({"event":"policy","device_policy":{"mode":"restricted",)"
              R"("permission_ceiling":7,"policy_version":9,"updated_at_ms":456},)"
              R"("reason":"tightened"})",
              event),
          "a pushed policy event parses");
    check_text(event.reason, "tightened", "the policy reason is kept");
    check(event.has_policy && event.policy.policy_version == 9,
          "the pushed policy version is kept");
    check(event.policy.permission_ceiling == 7, "the pushed policy ceiling is kept");

    check(chast::host::parse_tunnel_event(
              R"({"event":"control_policy","device_policy":{"mode":"open","policy_version":2,"control_policy":"SIGNED-POLICY"}})", event),
          "a control policy application notification parses");
    check(event.has_policy && event.policy.control_policy == "SIGNED-POLICY",
          "the exact signed control policy reaches its native consumer");

    check(chast::host::parse_tunnel_event(
              R"({"event":"revoke","kid":"k-2026-11","reason":"rotation"})", event),
          "a revoke event parses");
    check_text(event.kid, "k-2026-11", "the revoked kid is kept");
    check_text(event.reason, "rotation", "the revoke reason is kept");
    check(!event.has_policy, "a revoke event carries no policy");

    check(chast::host::parse_tunnel_event(
              R"({"event":"policy","reason":"policy removed"})", event),
          "a policy-delete event parses without a statement");
    check(!event.has_policy && event.reason == "policy removed",
          "a policy delete relaxes without a statement");
}

void test_executable_paths() {
    check(chast::host::tunnel_executable_for(L"C:\\Program Files\\chast\\chast-host.exe") ==
              L"C:\\Program Files\\chast\\chast-tunnel.exe",
          "the agent sits next to the host executable");
    check(chast::host::tunnel_executable_for(L"chast-host.exe") == L"chast-tunnel.exe",
          "a relative host path yields a relative sibling");
    check(chast::host::tunnel_executable_for(L"C:/build/Release/chast-host.exe") ==
              L"C:/build/Release/chast-tunnel.exe",
          "forward slashes survive the sibling rule");

    SetEnvironmentVariableW(L"CHAST_TUNNEL", L"C:\\staging\\chast-tunnel.exe");
    check(chast::host::tunnel_executable() == L"C:\\staging\\chast-tunnel.exe",
          "CHAST_TUNNEL overrides the sibling path");
    SetEnvironmentVariableW(L"CHAST_TUNNEL", nullptr);
    const std::wstring fallback = chast::host::tunnel_executable();
    check(fallback.size() > 15 && fallback.find(L"chast-tunnel.exe") != std::wstring::npos,
          "without an override the sibling is used");
}

chast::HostSettings valid_settings() {
    chast::HostSettings settings;
    settings.port = 4433;
    settings.tunnel = true;
    settings.server_url = "https://rendezvous.example.com";
    settings.tunnel_id = "devbox.office";
    settings.tunnel_key = "host secret 123";
    settings.tunnel_listen = "0.0.0.0:14434";
    return settings;
}

void test_command_line() {
    chast::HostSettings settings = valid_settings();
    settings.server_key = "server secret";
    settings.proxy = "socks5://proxy-user:proxy-secret@127.0.0.1:10808";
    settings.tls_ca = "D:\\证书\\relay ca.pem";
    settings.tunnel_old_id = "devbox.home";
    const std::wstring command = chast::host::tunnel_command_line(
        L"C:\\Program Files\\chast\\chast-tunnel.exe", settings, 4433, "AA:BB:CC");

    check(contains(command, L"\"C:\\Program Files\\chast\\chast-tunnel.exe\" host"),
          "the executable is quoted and followed by host mode");
    check(contains(command, L"--old-id devbox.home"),
          "a pending old id is passed for migration");
    check(contains(command, L"--lan-discovery=true"),
          "LAN discovery defaults are explicit in the child launch");
    settings.lan_discovery = false;
    const auto discovery_off = chast::host::tunnel_command_line(
        L"chast-tunnel.exe", settings, 4433, "AA:BB:CC");
    check(contains(discovery_off, L"--lan-discovery=false") &&
          !contains(discovery_off, L"--lan-discovery=true") &&
          contains(discovery_off, L"--fingerprint AA:BB:CC"),
          "disabling LAN discovery uses Go bool syntax and retains subsequent flags");
    check(contains(command, L"--server https://rendezvous.example.com"),
          "the service URL is passed");
    check(contains(command, L"--id devbox.office"), "the device id is passed");
    check(contains(command, L"--key-stdin") && !contains(command, L"host secret 123"),
          "device key travels over stdin, never argv");
    check(contains(command, L"--local 127.0.0.1:4433"),
          "the local listen port is the host QUIC port");
    check(contains(command, L"--listen 0.0.0.0:14434"), "the tunnel listener is passed");
    check(contains(command, L"--server-key-stdin") && !contains(command, L"server secret"),
          "server key travels over stdin, never argv");
    check(!contains(command, L"--host-key"),
          "without a host key the management key is sent for registration");
    check(contains(command, L"--proxy-stdin") && !contains(command, L"proxy-secret"),
          "proxy credentials travel over stdin, never argv");
    check(contains(command, L"--tls-ca \"D:\\证书\\relay ca.pem\""),
          "the configured private CA path is passed as a quoted argument");

    settings.host_key = "host register secret";
    const std::wstring with_host_key = chast::host::tunnel_command_line(
        L"chast-tunnel.exe", settings, 4433, "");
    check(contains(with_host_key, L"--host-key-stdin") && !contains(with_host_key, L"host register secret"),
          "configured host key travels over stdin, never argv");
    check(!contains(with_host_key, L"--server-key"),
          "the management key is not leaked once a host key is configured");
    settings.host_key.clear();
    check(contains(command, L"--fingerprint AA:BB:CC"), "the certificate fingerprint is passed");

    settings.server_key.clear();
    settings.proxy.clear();
    settings.tls_ca.clear();
    const std::wstring without_optional =
        chast::host::tunnel_command_line(L"chast-tunnel.exe", settings, 4433, "");
    check(!contains(without_optional, L"--server-key"),
          "an empty server key leaves out the flag");
    check(!contains(without_optional, L"--proxy"), "an empty proxy leaves out the flag");
    check(!contains(without_optional, L"--tls-ca"),
          "an empty private CA path leaves system trust in effect");
    check(!contains(without_optional, L"--fingerprint"),
          "an empty fingerprint leaves out the flag");
    check(!contains(without_optional, L"--audit-spool"),
          "an empty audit spool leaves out the flag");
    check(!contains(without_optional, L"--policy-state"),
          "an empty policy cache leaves out the flag");
    check(!contains(without_optional, L"--policy-ack"),
          "an empty policy acknowledgement leaves out the flag");
    check(!contains(without_optional, L"--live-state"),
          "an unmanaged host publishes no live connection snapshot");
    check(!contains(without_optional, L"--upload-recordings") &&
              !contains(without_optional, L"--recording-queue"),
          "host recording uploads stay disabled unless explicitly opted in");

    settings.audit_spool = "C:\\ProgramData\\chast\\host.audit.jsonl";
    const std::wstring with_spool =
        chast::host::tunnel_command_line(L"chast-tunnel.exe", settings, 4433, "");
    check(contains(with_spool, L"--audit-spool C:\\ProgramData\\chast\\host.audit.jsonl"),
          "the audit spool is passed for the agent to forward");

    settings.policy_state = "C:\\ProgramData\\chast\\host.policy.json";
    settings.access_issuer = "chast.example";
    settings.access_kid = "primary";
    settings.access_public_key = "A6EHv_POEL4dcN0Y50vAmWfk1jCbpQ1fHdyGZBJVMbg";
    settings.access_keys.push_back({"rotation", "A6EHv_POEL4dcN0Y50vAmWfk1jCbpQ1fHdyGZBJVMbg"});
    const std::wstring with_policy =
        chast::host::tunnel_command_line(L"chast-tunnel.exe", settings, 4433, "");
    check(contains(with_policy, L"--policy-state C:\\ProgramData\\chast\\host.policy.json"),
          "the shared policy cache is passed to the agent");
    check(contains(with_policy,
                   L"--live-state C:\\ProgramData\\chast\\host.policy.json.live-connections"),
          "the live connection snapshot sits beside the policy cache");
    check(contains(with_policy,L"--access-issuer chast.example") &&
          contains(with_policy,L"--access-pin primary:A6EHv_POEL4dcN0Y50vAmWfk1jCbpQ1fHdyGZBJVMbg") &&
          contains(with_policy,L"--access-pin rotation:A6EHv_POEL4dcN0Y50vAmWfk1jCbpQ1fHdyGZBJVMbg"),
          "the agent receives the same primary and rotation access pins as its native host");

    {
        const std::string key_a = "A6EHv_POEL4dcN0Y50vAmWfk1jCbpQ1fHdyGZBJVMbg";
        const std::string key_b = "B6EHv_POEL4dcN0Y50vAmWfk1jCbpQ1fHdyGZBJVMbg";
        chast::HostSettings pins = settings;
        pins.access_kid = " primary ";
        pins.access_public_key = key_a;
        pins.access_keys.clear();
        pins.access_keys.push_back({"primary", key_a});
        pins.access_keys.push_back({" rotation", key_a + " "});
        pins.access_keys.push_back({"rotation", key_b});
        const std::wstring line =
            chast::host::tunnel_command_line(L"chast-tunnel.exe", pins, 4433, "");
        auto count = [&line](const std::wstring& part) {
            size_t found = 0;
            for (size_t at = line.find(part); at != std::wstring::npos;
                 at = line.find(part, at + part.size())) {
                ++found;
            }
            return found;
        };
        check(count(L"--access-pin ") == 2 &&
                  count(L"--access-pin primary:" + std::wstring(key_a.begin(), key_a.end())) == 1 &&
                  count(L"--access-pin rotation:" + std::wstring(key_b.begin(), key_b.end())) == 1,
              "access pins are trimmed and a repeated kid is passed once with its last key");

        pins.access_kid = "primary";
        pins.access_public_key.clear();
        pins.access_keys.clear();
        pins.access_keys.push_back({"rotation", key_a});
        const std::wstring half =
            chast::host::tunnel_command_line(L"chast-tunnel.exe", pins, 4433, "");
        check(!contains(half, L"--access-pin primary") &&
                  contains(half, L"--access-pin rotation:" + std::wstring(key_a.begin(), key_a.end())),
              "a half-configured primary pin is skipped instead of failing the agent");

        pins.access_kid.clear();
        pins.access_keys.clear();
        const std::wstring none =
            chast::host::tunnel_command_line(L"chast-tunnel.exe", pins, 4433, "");
        check(!contains(none, L"--access-issuer") && !contains(none, L"--access-pin"),
              "an issuer without any usable pin is not passed to the agent");
    }

    settings.policy_ack = "C:\\ProgramData\\chast\\host.policy-ack.json";
    const std::wstring with_ack =
        chast::host::tunnel_command_line(L"chast-tunnel.exe", settings, 4433, "");
    check(contains(with_ack, L"--policy-ack C:\\ProgramData\\chast\\host.policy-ack.json"),
          "the acknowledgement path is passed to the agent");

    settings.upload_recordings = true;
    settings.recording_upload_queue = "C:\\ProgramData\\chast\\host.recording-queue";
    const std::wstring with_recording_upload = chast::host::tunnel_command_line(
        L"chast-tunnel.exe", settings, 4433, "");
    check(contains(with_recording_upload, L"--upload-recordings") &&
              contains(with_recording_upload,
                       L"--recording-queue C:\\ProgramData\\chast\\host.recording-queue"),
          "the explicit archive opt-in passes its durable task directory");

    const std::wstring quote_test = chast::host::tunnel_command_line(
        L"chast-tunnel.exe", settings, 4433, "a\"b");
    check(contains(quote_test, L"--fingerprint \"a\\\"b\""),
          "an embedded quote is escaped inside the argument");
}

void test_validation() {
    std::string error;
    chast::HostSettings settings = valid_settings();
    settings.tunnel = false;
    settings.server_url.clear();
    settings.tunnel_id.clear();
    settings.tunnel_key.clear();
    settings.tunnel_listen.clear();
    check(chast::host::validate_tunnel_settings(settings, &error),
          "a disabled tunnel ignores the service fields");

    settings.upload_recordings = true;
    check(!chast::host::validate_tunnel_settings(settings, &error) &&
              error.find("隧道") != std::string::npos,
          "host recording archive cannot be enabled without its tunnel");

    settings = valid_settings();
    settings.server_url.clear();
    check(!chast::host::validate_tunnel_settings(settings, &error) &&
              error.find("服务器地址") != std::string::npos,
          "an enabled tunnel needs a service URL");

    settings = valid_settings();
    settings.server_url = "ftp://example.com";
    check(!chast::host::validate_tunnel_settings(settings, &error),
          "a non-http service URL is rejected");

    settings = valid_settings();
    settings.tunnel_id = "bad id";
    error.clear();
    check(!chast::host::validate_tunnel_settings(settings, &error) &&
              error.find("设备 ID") != std::string::npos,
          "an invalid device id is rejected");

    settings = valid_settings();
    settings.tunnel_key = "short";
    error.clear();
    check(!chast::host::validate_tunnel_settings(settings, &error) &&
              error.find("设备密钥") != std::string::npos,
          "a short device key is rejected");

    settings = valid_settings();
    settings.server_key = std::string(300, 's');
    error.clear();
    check(!chast::host::validate_tunnel_settings(settings, &error) &&
              error.find("服务器密钥") != std::string::npos,
          "an oversized server key is rejected");

    settings = valid_settings();
    settings.host_key = std::string(300, 'h');
    error.clear();
    check(!chast::host::validate_tunnel_settings(settings, &error) &&
              error.find("主机密钥") != std::string::npos,
          "an oversized host key is rejected");

    settings = valid_settings();
    settings.proxy = "127.0.0.1:10808";
    error.clear();
    check(!chast::host::validate_tunnel_settings(settings, &error) &&
              error.find("代理") != std::string::npos,
          "a proxy without a scheme is rejected");

    settings = valid_settings();
    settings.proxy = "socks5://127.0.0.1:10808";
    error.clear();
    check(chast::host::validate_tunnel_settings(settings, &error) && error.empty(),
          "a socks5 proxy validates");

    settings = valid_settings();
    settings.tls_ca = "relative-ca.pem";
    error.clear();
    check(!chast::host::validate_tunnel_settings(settings, &error) &&
              error.find("绝对路径") != std::string::npos,
          "a relative private CA path is rejected");

    settings = valid_settings();
    const auto ca_path = std::filesystem::temp_directory_path() /
                         (L"chast-tunnel-ca-" + std::to_wstring(GetCurrentProcessId()) + L".pem");
    {
        std::ofstream ca_file(ca_path, std::ios::binary | std::ios::trunc);
        ca_file << "test";
    }
    settings.tls_ca = utf8(ca_path.wstring());
    error.clear();
    check(chast::host::validate_tunnel_settings(settings, &error) && error.empty(),
          "an existing absolute private CA file validates");
    std::error_code remove_error;
    std::filesystem::remove(ca_path, remove_error);
    settings.tls_ca += ".missing";
    check(!chast::host::validate_tunnel_settings(settings, &error),
          "a missing private CA file is rejected when the tunnel is enabled");

    settings = valid_settings();
    settings.tunnel_listen = "127.0.0.1:0";
    error.clear();
    check(!chast::host::validate_tunnel_settings(settings, &error),
          "an invalid tunnel listener is rejected");

    settings = valid_settings();
    settings.tunnel_listen = "0.0.0.0:4433";
    error.clear();
    check(!chast::host::validate_tunnel_settings(settings, &error) &&
              error.find("QUIC") != std::string::npos,
          "the tunnel cannot reuse the host QUIC port");

    settings = valid_settings();
    error.clear();
    check(chast::host::validate_tunnel_settings(settings, &error) && error.empty(),
          "a complete service configuration validates");

    settings.upload_recordings = true;
    settings.recording_upload_queue = "C:\\ProgramData\\chast\\host.recording-queue";
    error.clear();
    check(chast::host::validate_tunnel_settings(settings, &error) && error.empty(),
          "an explicitly configured recording queue validates");
    settings.recording_upload_queue = "relative-queue";
    check(!chast::host::validate_tunnel_settings(settings, &error),
          "an enabled archive rejects a relative queue path");
}

int fake_agent() {
    const std::wstring command = GetCommandLineW();
    if (contains(command, L"secret") || !contains(command, L"--key-stdin")) return 90;
    std::string payload;
    char bytes[256];
    DWORD count = 0;
    while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), bytes, sizeof(bytes), &count, nullptr) && count) {
        payload.append(bytes, count);
        if (payload.size() > 1024) return 91;
    }
    std::string expected;
    if (contains(command, L"--host-key-stdin")) expected = "host register secret\n";
    else if (contains(command, L"--server-key-stdin")) expected = "server secret\n";
    expected += "host secret 123\n";
    if (contains(command, L"--proxy-stdin")) expected += "socks5://proxy-user:proxy-secret@127.0.0.1:10808\n";
    if (payload != expected) return 92;
    std::fputs(
        "{\"event\":\"ready\",\"listen\":\"0.0.0.0:14434\",\"host\":\"fake\","
        "\"punch\":\"127.0.0.1:5000\",\"relay\":\"127.0.0.1:5001\"}\n",
        stdout);
    std::fflush(stdout);
    std::fputs("{\"event\":\"viewer\",\"path\":\"relay\",\"remote\":\"127.0.0.1:5001\"}\n",
               stdout);
    std::fflush(stdout);
    wchar_t hold[8]{};
    if (GetEnvironmentVariableW(L"CHAST_TEST_TUNNEL_HOLD", hold,
                                static_cast<DWORD>(std::size(hold))) > 0) {
        Sleep(30000);
    }
    return 7;
}

struct Recorded {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<chast::host::TunnelEvent> events;
    std::vector<std::string> logs;
    bool exited = false;
    uint32_t exit_code = 0;
};

void test_process_lifecycle() {
    SetEnvironmentVariableW(L"CHAST_TUNNEL", own_executable().c_str());
    SetEnvironmentVariableW(L"CHAST_TEST_TUNNEL_HOLD", nullptr);

    for (int role = 0; role < 3; ++role) {
        Recorded recorded;
        chast::host::TunnelProcess process;
        std::string error;
        auto settings = valid_settings();
        if (role >= 1) settings.server_key = "server secret";
        if (role == 2) settings.host_key = "host register secret";
        settings.proxy = "socks5://proxy-user:proxy-secret@127.0.0.1:10808";
        const bool started = process.start(
            settings, 4433, "AA:BB",
            [&recorded](const chast::host::TunnelEvent& event) {
                std::lock_guard<std::mutex> lock(recorded.mutex);
                recorded.events.push_back(event);
                recorded.cv.notify_all();
            },
            [&recorded](const std::string& line) {
                std::lock_guard<std::mutex> lock(recorded.mutex);
                recorded.logs.push_back(line);
            },
            [&recorded](uint32_t code) {
                std::lock_guard<std::mutex> lock(recorded.mutex);
                recorded.exited = true;
                recorded.exit_code = code;
                recorded.cv.notify_all();
            },
            &error);
        check(started, "the tunnel child starts");
        if (!started) {
            std::printf("     start error: %s\n", error.c_str());
        }
        std::unique_lock<std::mutex> lock(recorded.mutex);
        const bool finished = recorded.cv.wait_for(lock, std::chrono::seconds(10),
                                                   [&recorded] { return recorded.exited; });
        lock.unlock();
        check(finished, "the child exit is reported");
        check(recorded.exit_code == 7, "the exit code is kept");
        check(!process.running(), "a finished child is not running");
        check(recorded.events.size() == 2, "both machine events are delivered");
        if (recorded.events.size() == 2) {
            check_text(recorded.events[0].event, "ready", "the first event is ready");
            check_text(recorded.events[0].host, "fake", "the ready device id is delivered");
            check_text(recorded.events[1].path, "relay", "the viewer path is delivered");
        }
        process.stop();
        check(!process.running(), "stopping an exited child is safe");
    }

    {
        SetEnvironmentVariableW(L"CHAST_TEST_TUNNEL_HOLD", L"1");
        Recorded recorded;
        chast::host::TunnelProcess process;
        std::string error;
        bool started = process.start(
            valid_settings(), 4433, "AA:BB",
            [&recorded](const chast::host::TunnelEvent& event) {
                std::lock_guard<std::mutex> lock(recorded.mutex);
                recorded.events.push_back(event);
                recorded.cv.notify_all();
            },
            nullptr, nullptr, &error);
        check(started, "a holding tunnel child starts");
        {
            std::unique_lock<std::mutex> lock(recorded.mutex);
            recorded.cv.wait_for(lock, std::chrono::seconds(10),
                                 [&recorded] { return !recorded.events.empty(); });
        }
        SetEnvironmentVariableW(L"CHAST_TEST_TUNNEL_HOLD", nullptr);
        const auto begin = std::chrono::steady_clock::now();
        process.stop();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - begin)
                                 .count();
        check(!process.running(), "stop ends a running child");
        check(elapsed < 5000, "stop returns instead of waiting for the agent");
    }
    SetEnvironmentVariableW(L"CHAST_TUNNEL", nullptr);
}

int run_parent_host() {
    const std::wstring tunnel_executable = environment(L"CHAST_PARENT_TUNNEL_EXE");
    if (tunnel_executable.empty() ||
        !SetEnvironmentVariableW(L"CHAST_TUNNEL", tunnel_executable.c_str())) {
        std::fputs("missing or invalid CHAST_PARENT_TUNNEL_EXE\n", stderr);
        return 2;
    }

    chast::HostSettings settings = valid_settings();
    settings.server_url = environment_utf8(L"CHAST_PARENT_SERVER");
    settings.server_key = environment_utf8(L"CHAST_PARENT_SERVER_KEY");
    settings.carrier = false;
    settings.tunnel_key = "cpp-parent-device-secret";
    settings.tunnel_id = "cpp-parent-host";
    settings.tunnel_listen = environment_utf8(L"CHAST_PARENT_LISTEN");
    settings.proxy = environment_utf8(L"CHAST_PARENT_PROXY");
    settings.tls_ca = environment_utf8(L"CHAST_PARENT_CA");
    settings.recording_upload_queue = environment_utf8(L"CHAST_PARENT_QUEUE");
    settings.upload_recordings = true;

    struct State {
        std::mutex mutex;
        std::condition_variable changed;
        bool ready = false;
        bool exited = false;
        uint32_t exit_code = 0;
    } state;
    chast::host::TunnelProcess process;
    std::string error;
    if (!process.start(
            settings, 4433, "",
            [&state](const chast::host::TunnelEvent& event) {
                if (event.event != "ready") return;
                std::lock_guard<std::mutex> lock(state.mutex);
                state.ready = true;
                state.changed.notify_all();
            },
            [](const std::string& line) {
                std::fprintf(stderr, "%s\n", line.c_str());
                std::fflush(stderr);
            },
            [&state](uint32_t code) {
                std::lock_guard<std::mutex> lock(state.mutex);
                state.exited = true;
                state.exit_code = code;
                state.changed.notify_all();
            },
            &error)) {
        std::fprintf(stderr, "TunnelProcess.start failed: %s\n", error.c_str());
        return 3;
    }
    std::fprintf(stderr, "CHAST_TUNNEL_PID=%u\n", process.process_id());
    std::fflush(stderr);

    std::unique_lock<std::mutex> lock(state.mutex);
    const bool signaled = state.changed.wait_for(lock, std::chrono::seconds(20), [&state] {
        return state.ready || state.exited;
    });
    if (!signaled || !state.ready) {
        const uint32_t code = state.exit_code;
        lock.unlock();
        process.stop();
        std::fprintf(stderr, "tunnel child did not become ready (exit code %u)\n", code);
        return 4;
    }
    std::fputs("{\"event\":\"ready\"}\n", stdout);
    std::fflush(stdout);
    state.changed.wait(lock, [&state] { return state.exited; });
    return state.exit_code == 0 ? 0 : 5;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv != nullptr && argc > 1 && std::wstring(argv[1]) == L"host") {
        LocalFree(argv);
        return fake_agent();
    }
    if (argv != nullptr && argc > 1 && std::wstring(argv[1]) == L"--parent-host") {
        LocalFree(argv);
        return run_parent_host();
    }
    LocalFree(argv);

    test_json_field();
    test_event_parse();
    test_executable_paths();
    test_command_line();
    test_validation();
    test_process_lifecycle();
    if (failures != 0) {
        std::printf("host tunnel checks FAILED (%d)\n", failures);
        return 1;
    }
    std::printf("host tunnel checks passed\n");
    return 0;
}
