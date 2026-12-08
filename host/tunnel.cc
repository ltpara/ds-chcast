#include "tunnel.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>
#include <vector>

#include "platform.h"

namespace chast::host {

namespace {

std::wstring quote_argument(const std::wstring& argument) {
    if (!argument.empty() && argument.find_first_of(L" \t\"") == std::wstring::npos) {
        return argument;
    }
    std::wstring quoted = L"\"";
    size_t backslashes = 0;
    for (wchar_t c : argument) {
        if (c == L'\\') {
            ++backslashes;
        } else if (c == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
            backslashes = 0;
        } else {
            quoted.append(backslashes, L'\\');
            backslashes = 0;
            quoted.push_back(c);
        }
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

void append_utf8(std::string& out, unsigned int code) {
    if (code <= 0x7F) {
        out.push_back(static_cast<char>(code));
    } else if (code <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (code >> 6)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xE0 | (code >> 12)));
        out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
    }
}

}  // namespace

std::string json_string_field(const std::string& json, const std::string& name) {
    const std::string needle = "\"" + name + "\"";
    size_t search = 0;
    while (search < json.size()) {
        const size_t pos = json.find(needle, search);
        if (pos == std::string::npos) {
            return {};
        }
        search = pos + needle.size();
        // Only match keys: a value may itself be the same word, most visibly
        // in {"event":"relay","relay":"..."}.
        size_t before = pos;
        while (before > 0 && (json[before - 1] == ' ' || json[before - 1] == '\t')) {
            --before;
        }
        if (before == 0 || (json[before - 1] != '{' && json[before - 1] != ',')) {
            continue;
        }
        size_t cursor = pos + needle.size();
        while (cursor < json.size() && (json[cursor] == ' ' || json[cursor] == '\t')) {
            ++cursor;
        }
        if (cursor >= json.size() || json[cursor] != ':') {
            continue;
        }
        ++cursor;
        while (cursor < json.size() && (json[cursor] == ' ' || json[cursor] == '\t')) {
            ++cursor;
        }
        if (cursor >= json.size() || json[cursor] != '"') {
            return {};
        }
        ++cursor;
        std::string value;
        while (cursor < json.size()) {
            const char c = json[cursor++];
            if (c == '"') {
                return value;
            }
            if (c != '\\') {
                value.push_back(c);
                continue;
            }
            if (cursor >= json.size()) {
                return {};
            }
            const char escaped = json[cursor++];
            switch (escaped) {
                case '"':
                case '\\':
                case '/':
                    value.push_back(escaped);
                    break;
                case 'b':
                    value.push_back('\b');
                    break;
                case 'f':
                    value.push_back('\f');
                    break;
                case 'n':
                    value.push_back('\n');
                    break;
                case 'r':
                    value.push_back('\r');
                    break;
                case 't':
                    value.push_back('\t');
                    break;
                case 'u': {
                    if (cursor + 4 > json.size()) {
                        return {};
                    }
                    unsigned int code = 0;
                    for (int i = 0; i < 4; ++i) {
                        const int digit = hex_value(json[cursor++]);
                        if (digit < 0) {
                            return {};
                        }
                        code = (code << 4) | static_cast<unsigned int>(digit);
                    }
                    append_utf8(value, code);
                    break;
                }
                default:
                    value.push_back(escaped);
                    break;
            }
        }
        return {};
    }
    return {};
}

bool json_object_field(const std::string& json, const std::string& name, std::string& object) {
    const std::string needle = "\"" + name + "\"";
    size_t search = 0;
    while (search < json.size()) {
        const size_t pos = json.find(needle, search);
        if (pos == std::string::npos) {
            return false;
        }
        search = pos + needle.size();
        size_t before = pos;
        while (before > 0 && (json[before - 1] == ' ' || json[before - 1] == '\t')) {
            --before;
        }
        if (before == 0 || (json[before - 1] != '{' && json[before - 1] != ',')) {
            continue;
        }
        size_t cursor = pos + needle.size();
        while (cursor < json.size() && (json[cursor] == ' ' || json[cursor] == '\t')) {
            ++cursor;
        }
        if (cursor >= json.size() || json[cursor] != ':') {
            continue;
        }
        ++cursor;
        while (cursor < json.size() && (json[cursor] == ' ' || json[cursor] == '\t')) {
            ++cursor;
        }
        if (cursor >= json.size() || json[cursor] != '{') {
            return false;
        }
        const size_t begin = cursor;
        int depth = 0;
        bool in_string = false;
        while (cursor < json.size()) {
            const char c = json[cursor++];
            if (in_string) {
                if (c == '\\') {
                    ++cursor;
                } else if (c == '"') {
                    in_string = false;
                }
                continue;
            }
            if (c == '"') {
                in_string = true;
            } else if (c == '{') {
                ++depth;
            } else if (c == '}') {
                if (--depth == 0) {
                    object = json.substr(begin, cursor - begin);
                    return true;
                }
            }
        }
        return false;
    }
    return false;
}

long long json_integer_field(const std::string& json, const std::string& name) {
    const std::string needle = "\"" + name + "\"";
    size_t search = 0;
    while (search < json.size()) {
        const size_t pos = json.find(needle, search);
        if (pos == std::string::npos) {
            return -1;
        }
        search = pos + needle.size();
        size_t before = pos;
        while (before > 0 && (json[before - 1] == ' ' || json[before - 1] == '\t')) {
            --before;
        }
        if (before == 0 || (json[before - 1] != '{' && json[before - 1] != ',')) {
            continue;
        }
        size_t cursor = pos + needle.size();
        while (cursor < json.size() && (json[cursor] == ' ' || json[cursor] == '\t')) {
            ++cursor;
        }
        if (cursor >= json.size() || json[cursor] != ':') {
            continue;
        }
        ++cursor;
        while (cursor < json.size() && (json[cursor] == ' ' || json[cursor] == '\t')) {
            ++cursor;
        }
        bool negative = false;
        if (cursor < json.size() && json[cursor] == '-') {
            negative = true;
            ++cursor;
        }
        const size_t digits = cursor;
        long long value = 0;
        while (cursor < json.size() && json[cursor] >= '0' && json[cursor] <= '9') {
            value = value * 10 + (json[cursor] - '0');
            ++cursor;
        }
        if (cursor == digits) {
            return -1;
        }
        return negative ? -value : value;
    }
    return -1;
}

bool parse_tunnel_event(const std::string& line, TunnelEvent& event) {
    size_t begin = 0;
    while (begin < line.size() && std::isspace(static_cast<unsigned char>(line[begin]))) {
        ++begin;
    }
    if (begin >= line.size() || line[begin] != '{') {
        return false;
    }
    event = TunnelEvent{};
    event.event = json_string_field(line, "event");
    if (event.event != "ready" && event.event != "viewer" && event.event != "relay" &&
        event.event != "policy" && event.event != "revoke" && event.event != "control_policy") {
        return false;
    }
    event.listen = json_string_field(line, "listen");
    event.host = json_string_field(line, "host");
    event.path = json_string_field(line, "path");
    event.remote = json_string_field(line, "remote");
    event.punch = json_string_field(line, "punch");
    event.relay = json_string_field(line, "relay");
    event.migrated_from = json_string_field(line, "migrated_from");
    event.kid = json_string_field(line, "kid");
    event.reason = json_string_field(line, "reason");
    std::string policy_object;
    if (json_object_field(line, "device_policy", policy_object)) {
        event.has_policy = true;
        event.policy.mode = json_string_field(policy_object, "mode");
        event.policy.control_policy = json_string_field(policy_object, "control_policy");
        const long long ceiling = json_integer_field(policy_object, "permission_ceiling");
        if (ceiling >= 0 && ceiling <= 0xFFFFFFFFLL) {
            event.policy.permission_ceiling = static_cast<uint32_t>(ceiling);
        }
        const long long version = json_integer_field(policy_object, "policy_version");
        if (version > 0 && version <= 0xFFFFFFFFLL) {
            event.policy.policy_version = static_cast<uint32_t>(version);
        }
        const long long updated = json_integer_field(policy_object, "updated_at_ms");
        if (updated >= 0) {
            event.policy.updated_at_ms = updated;
        }
    }
    return true;
}

namespace {

std::string trim_pin_text(const std::string& text) {
    const char* const blanks = " \t\r\n\v\f";
    const size_t first = text.find_first_not_of(blanks);
    if (first == std::string::npos) {
        return {};
    }
    const size_t last = text.find_last_not_of(blanks);
    return text.substr(first, last - first + 1);
}

// Mirrors the native verifier's pin set: kids and keys are trimmed, a repeated
// kid keeps its last key, and a half-configured primary pin is skipped (the
// native host then builds no verifier at all and stays fail-closed).
std::vector<std::pair<std::string, std::string>> agent_access_pins(const HostSettings& settings) {
    std::vector<std::pair<std::string, std::string>> pins;
    auto add_pin = [&pins](const std::string& raw_kid, const std::string& raw_key) {
        const std::string kid = trim_pin_text(raw_kid);
        const std::string key = trim_pin_text(raw_key);
        if (kid.empty() || key.empty() || kid.find(':') != std::string::npos ||
            key.find_first_of(" \t\r\n\v\f") != std::string::npos) {
            return;
        }
        for (auto& pin : pins) {
            if (pin.first == kid) {
                pin.second = key;
                return;
            }
        }
        pins.emplace_back(kid, key);
    };
    if (!settings.access_kid.empty() && !settings.access_public_key.empty()) {
        add_pin(settings.access_kid, settings.access_public_key);
    }
    for (const auto& pin : settings.access_keys) {
        add_pin(pin.kid, pin.public_key);
    }
    return pins;
}

}  // namespace

std::wstring tunnel_executable_for(const std::wstring& host_executable) {
    std::filesystem::path path(host_executable);
    path.replace_filename(L"chast-tunnel.exe");
    return path.wstring();
}

std::wstring tunnel_executable() {
    wchar_t override_path[32768]{};
    const DWORD length =
        GetEnvironmentVariableW(L"CHAST_TUNNEL", override_path,
                                static_cast<DWORD>(std::size(override_path)));
    if (length > 0 && length < static_cast<DWORD>(std::size(override_path))) {
        return std::wstring(override_path, length);
    }
    return tunnel_executable_for(executable_path());
}

std::wstring tunnel_command_line(const std::wstring& executable, const HostSettings& settings,
                                 uint16_t local_port, const std::string& fingerprint) {
    std::wstring command = quote_argument(executable);
    command += L" host";
    auto add = [&command](const wchar_t* flag, const std::wstring& value) {
        command += L" ";
        command += flag;
        command += L" ";
        command += quote_argument(value);
    };
    add(L"--server", widen(settings.server_url));
    add(L"--id", widen(settings.tunnel_id));
    if (!settings.tunnel_old_id.empty()) {
        add(L"--old-id", widen(settings.tunnel_old_id));
    }
    command += L" --key-stdin";
    add(L"--local", L"127.0.0.1:" + std::to_wstring(local_port));
    add(L"--listen", widen(settings.tunnel_listen));
    // Go bool flags require =false: a separate "false" is a positional arg
    // and would leave discovery enabled (and stop parsing subsequent flags).
    command += settings.lan_discovery ? L" --lan-discovery=true" : L" --lan-discovery=false";
    if (settings.carrier && local_port != 0 && local_port < 65535) {
        // The carrier binds the same address as QUIC, but the agent always
        // reaches it over loopback when QUIC listens on a wildcard.
        const std::wstring carrier_host =
            (settings.bind_address.empty() || settings.bind_address == "0.0.0.0" ||
             settings.bind_address == "::")
                ? L"127.0.0.1"
                : widen(settings.bind_address);
        add(L"--carrier",
            carrier_host + L":" + std::to_wstring(static_cast<unsigned>(local_port) + 1));
    }
    // Registration and signed audit uploads use the host role key. The
    // management key is only sent when no separate host key is configured.
    if (!settings.host_key.empty()) {
        command += L" --host-key-stdin";
    } else if (!settings.server_key.empty()) {
        command += L" --server-key-stdin";
    }
    if (!settings.proxy.empty()) {
        command += L" --proxy-stdin";
    }
    if (!settings.tls_ca.empty()) {
        add(L"--tls-ca", widen(settings.tls_ca));
    }
    if (!settings.audit_spool.empty()) {
        // The agent signs and forwards the host's inbound audit records from
        // this spool; the path is shared with the host process, not a secret.
        add(L"--audit-spool", widen(settings.audit_spool));
    }
    if (settings.upload_recordings) {
        command += L" --upload-recordings";
        add(L"--recording-queue", widen(settings.recording_upload_queue));
    }
    if (!settings.policy_state.empty()) {
        // The agent caches the server's device policy there; the host reads
        // the same file as its managed marker.
        add(L"--policy-state", widen(settings.policy_state));
        // The host writes its viewer snapshot beside the policy file and the
        // agent turns accepted disconnects into commands in the matching
        // ".commands" file. Unmanaged hosts publish neither.
        add(L"--live-state", widen(settings.policy_state) + L".live-connections");
    }
    const auto pins = agent_access_pins(settings);
    const std::string issuer = trim_pin_text(settings.access_issuer);
    if (!issuer.empty() && !pins.empty()) {
        // The agent only verifies control policies; the native host verifies
        // them again with its own pins, so an incomplete set is left out
        // rather than handed to the agent as a startup error.
        add(L"--access-issuer", widen(issuer));
        for (const auto& pin : pins) {
            add(L"--access-pin", widen(pin.first + ":" + pin.second));
        }
    }
    if (!settings.policy_ack.empty()) {
        // The host writes this after it accepted the current policy version;
        // the agent signs the server receipt only when the contents match.
        add(L"--policy-ack", widen(settings.policy_ack));
    }
    if (!settings.control_role_receipt_spool.empty()) {
        // The native service worker publishes redacted immutable snapshots in
        // this protected directory. The agent signs them and consumes each
        // file only after the server confirms its idempotent receipt write.
        add(L"--control-role-receipt-spool",
            widen(settings.control_role_receipt_spool));
    }
    if (!fingerprint.empty()) {
        add(L"--fingerprint", widen(fingerprint));
    }
    return command;
}

bool validate_tunnel_settings(const HostSettings& settings, std::string* error) {
    auto fail = [error](const std::string& message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };
    if (settings.upload_recordings && !settings.tunnel) {
        return fail("主机录制归档需要启用服务端隧道");
    }
    if (settings.upload_recordings &&
        (settings.recording_upload_queue.empty() ||
         !std::filesystem::path(settings.recording_upload_queue).is_absolute())) {
        return fail("主机录制归档队列路径无效");
    }
    std::filesystem::path ca_path;
    if (!settings.tls_ca.empty()) {
        if (settings.tls_ca.find_first_of("\r\n") != std::string::npos ||
            settings.tls_ca.find('\0') != std::string::npos) {
            return fail("私有 CA PEM 路径无效");
        }
        ca_path = std::filesystem::path(widen(settings.tls_ca));
        if (!ca_path.is_absolute()) {
            return fail("私有 CA PEM 路径必须是绝对路径");
        }
    }
    if (!settings.tunnel) {
        return true;
    }
    if (!settings.tls_ca.empty()) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(ca_path, ec) || ec) {
            return fail("私有 CA PEM 文件不存在或不可读取");
        }
        std::ifstream ca_file(ca_path, std::ios::binary);
        if (!ca_file) {
            return fail("私有 CA PEM 文件不存在或不可读取");
        }
    }
    if (settings.server_url.empty()) {
        return fail("尚未填写服务器地址");
    }
    std::string normalized;
    if (!parse_server_url(settings.server_url, normalized)) {
        return fail("服务器地址无效，需要 http:// 或 https:// 地址");
    }
    if (!parse_tunnel_id(settings.tunnel_id, normalized)) {
        return fail("设备 ID 需要 1..64 个字母、数字、'.'、'_' 或 '-'，且以字母或数字开头结尾");
    }
    if (!valid_tunnel_key(settings.tunnel_key)) {
        return fail("设备密钥需要 8..128 个可打印字符，且不能包含引号或反斜杠");
    }
    if (!valid_server_key(settings.server_key)) {
        return fail("服务器密钥需要最多 256 个可打印字符，且不能包含引号或反斜杠");
    }
    if (!valid_server_key(settings.host_key)) {
        return fail("主机密钥需要最多 256 个可打印字符，且不能包含引号或反斜杠");
    }
    if (!parse_proxy_url(settings.proxy, normalized)) {
        return fail("出站代理地址无效，需要 http://、https://、socks5:// 或 socks5h:// 且包含端口");
    }
    if (!parse_tunnel_listen(settings.tunnel_listen, normalized)) {
        return fail("隧道监听地址无效，需要 host:port");
    }
    uint16_t tunnel_port = 0;
    if (!tunnel_listen_port(settings.tunnel_listen, tunnel_port)) {
        return fail("隧道监听端口无效");
    }
    if (tunnel_port == settings.port) {
        return fail("隧道监听端口不能与主机 QUIC 端口相同");
    }
    return true;
}

TunnelProcess::~TunnelProcess() {
    stop();
}

bool TunnelProcess::start(const HostSettings& settings, uint16_t local_port,
                          const std::string& fingerprint, EventCallback on_event,
                          LogCallback on_log, ExitCallback on_exit, std::string* error) {
    if (process_ != nullptr) {
        if (running_) {
            if (error != nullptr) {
                *error = "隧道代理已在运行";
            }
            return false;
        }
        stop();
    }
    std::string problem;
    if (!validate_tunnel_settings(settings, &problem)) {
        if (error != nullptr) {
            *error = problem;
        }
        return false;
    }
    const std::wstring executable = tunnel_executable();
    const std::wstring command =
        tunnel_command_line(executable, settings, local_port, fingerprint);

    // Stdin wire order matches runHost: registration credential, device key,
    // proxy, omitting fields without a corresponding *-stdin flag.
    std::string credentials;
    const auto append_secret = [&credentials](const std::string& value) {
        if (value.find_first_of("\r\n") != std::string::npos ||
            value.find('\0') != std::string::npos) return false;
        credentials += value + '\n';
        return true;
    };
    const auto& role_key = settings.host_key.empty() ? settings.server_key : settings.host_key;
    if ((!role_key.empty() && !append_secret(role_key)) ||
        !append_secret(settings.tunnel_key) ||
        (!settings.proxy.empty() && !append_secret(settings.proxy)) || credentials.size() > 1024) {
        if (error) *error = "隧道代理凭据格式无效";
        return false;
    }

    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;
    HANDLE stdout_read = nullptr;
    HANDLE stdout_write = nullptr;
    HANDLE stderr_read = nullptr;
    HANDLE stderr_write = nullptr;
    HANDLE stdin_read = nullptr;
    HANDLE stdin_write = nullptr;
    const auto close_pipes = [&] {
        for (HANDLE handle : {stdout_read, stdout_write, stderr_read, stderr_write,
                              stdin_read, stdin_write}) {
            if (handle != nullptr) CloseHandle(handle);
        }
    };
    if (!CreatePipe(&stdout_read, &stdout_write, &attributes, 0) ||
        !CreatePipe(&stderr_read, &stderr_write, &attributes, 0) ||
        !CreatePipe(&stdin_read, &stdin_write, &attributes, 4096)) {
        const DWORD code = GetLastError();
        close_pipes();
        if (error != nullptr) {
            *error = "无法创建隧道代理管道（Windows 错误 " + std::to_string(code) + "）";
        }
        return false;
    }
    DWORD capacity = 0;
    DWORD written = 0;
    // Pre-fill one bounded message before launch. Check actual buffer capacity
    // so even a child that never reads stdin cannot block host startup.
    if (!SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0) ||
        !GetNamedPipeInfo(stdin_write, nullptr, &capacity, nullptr, nullptr) ||
        capacity < credentials.size() ||
        !WriteFile(stdin_write, credentials.data(), static_cast<DWORD>(credentials.size()),
                   &written, nullptr) || written != credentials.size()) {
        close_pipes();
        if (error) *error = "无法向隧道代理传递凭据";
        return false;
    }
    SecureZeroMemory(credentials.data(), credentials.size());
    CloseHandle(stdin_write);
    stdin_write = nullptr;

    // Only the three pipe handles may cross the process boundary. Inheriting
    // every inheritable handle would also hand the agent the host's QUIC
    // socket, which then keeps port 4433 bound after the host process dies.
    SIZE_T attribute_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_size);
    std::vector<BYTE> attribute_storage(attribute_size);
    auto* attribute_list =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_storage.data());
    HANDLE inherited[] = {stdout_write, stderr_write, stdin_read};
    if (!InitializeProcThreadAttributeList(attribute_list, 1, 0, &attribute_size)) {
        const DWORD code = GetLastError();
        close_pipes();
        if (error != nullptr) {
            *error = "无法准备隧道代理的启动属性（Windows 错误 " + std::to_string(code) + "）";
        }
        return false;
    }
    if (!UpdateProcThreadAttribute(attribute_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inherited, sizeof(inherited), nullptr, nullptr)) {
        const DWORD code = GetLastError();
        DeleteProcThreadAttributeList(attribute_list);
        close_pipes();
        if (error != nullptr) {
            *error = "无法准备隧道代理的启动属性（Windows 错误 " + std::to_string(code) + "）";
        }
        return false;
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.StartupInfo.wShowWindow = SW_HIDE;
    startup.StartupInfo.hStdOutput = stdout_write;
    startup.StartupInfo.hStdError = stderr_write;
    startup.StartupInfo.hStdInput = stdin_read;
    startup.lpAttributeList = attribute_list;
    PROCESS_INFORMATION process{};
    std::vector<wchar_t> command_buffer(command.begin(), command.end());
    command_buffer.push_back(L'\0');
    // Suspended until the agent is inside its own job, so a crash of this
    // process can never leave an unowned agent behind.
    const BOOL started = CreateProcessW(
        nullptr, command_buffer.data(), nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr,
        &startup.StartupInfo, &process);
    const DWORD start_error = GetLastError();
    DeleteProcThreadAttributeList(attribute_list);
    if (!started) {
        close_pipes();
        if (error != nullptr) {
            *error = "无法启动隧道代理（Windows 错误 " + std::to_string(start_error) + "）：" +
                     narrow(executable);
        }
        return false;
    }
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    bool bound = false;
    if (job != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        bound = SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                                        sizeof(limits)) != FALSE &&
                AssignProcessToJobObject(job, process.hProcess) != FALSE;
    }
    if (!bound) {
        const DWORD code = GetLastError();
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 5000);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        if (job != nullptr) {
            CloseHandle(job);
        }
        close_pipes();
        if (error != nullptr) {
            *error = "无法约束隧道代理的生命周期（Windows 错误 " + std::to_string(code) + "）";
        }
        return false;
    }
    if (ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 5000);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(job);
        close_pipes();
        if (error) *error = "无法恢复隧道代理线程";
        return false;
    }
    CloseHandle(stdout_write);
    CloseHandle(stderr_write);
    CloseHandle(stdin_read);
    CloseHandle(process.hThread);

    process_ = process.hProcess;
    job_ = job;
    stdout_read_ = stdout_read;
    stderr_read_ = stderr_read;
    on_event_ = std::move(on_event);
    on_log_ = std::move(on_log);
    on_exit_ = std::move(on_exit);
    running_ = true;
    finished_ = false;
    stopping_ = false;
    exit_code_ = 0;

    stdout_thread_ = CreateThread(nullptr, 0, stdout_entry, this, 0, nullptr);
    stderr_thread_ = CreateThread(nullptr, 0, stderr_entry, this, 0, nullptr);
    if (stdout_thread_ == nullptr || stderr_thread_ == nullptr) {
        if (error != nullptr) {
            *error = "无法创建隧道代理读取线程（Windows 错误 " +
                     std::to_string(GetLastError()) + "）";
        }
        stop();
        return false;
    }
    return true;
}

void TunnelProcess::stop() {
    if (process_ == nullptr) {
        running_ = false;
        return;
    }
    stopping_ = true;
    TerminateProcess(process_, 1);
    WaitForSingleObject(process_, 5000);
    if (stdout_thread_ != nullptr) {
        WaitForSingleObject(stdout_thread_, 5000);
        CloseHandle(stdout_thread_);
        stdout_thread_ = nullptr;
    }
    if (stderr_thread_ != nullptr) {
        WaitForSingleObject(stderr_thread_, 5000);
        CloseHandle(stderr_thread_);
        stderr_thread_ = nullptr;
    }
    if (stdout_read_ != nullptr) {
        CloseHandle(stdout_read_);
        stdout_read_ = nullptr;
    }
    if (stderr_read_ != nullptr) {
        CloseHandle(stderr_read_);
        stderr_read_ = nullptr;
    }
    CloseHandle(process_);
    process_ = nullptr;
    if (job_ != nullptr) {
        // Kills anything the agent itself may have left running.
        CloseHandle(job_);
        job_ = nullptr;
    }
    running_ = false;
}

bool TunnelProcess::running() const {
    return running_;
}

uint32_t TunnelProcess::exit_code() const {
    return exit_code_;
}

uint32_t TunnelProcess::process_id() const {
    return process_ == nullptr ? 0 : GetProcessId(process_);
}

DWORD WINAPI TunnelProcess::stdout_entry(void* self) {
    static_cast<TunnelProcess*>(self)->read_stdout();
    return 0;
}

DWORD WINAPI TunnelProcess::stderr_entry(void* self) {
    static_cast<TunnelProcess*>(self)->read_stderr();
    return 0;
}

void TunnelProcess::read_stdout() {
    read_lines(stdout_read_, true);
}

void TunnelProcess::read_stderr() {
    read_lines(stderr_read_, false);
}

void TunnelProcess::read_lines(HANDLE pipe, bool events) {
    std::string pending;
    char chunk[4096];
    DWORD read = 0;
    while (ReadFile(pipe, chunk, sizeof(chunk), &read, nullptr) && read > 0) {
        pending.append(chunk, read);
        size_t newline = 0;
        while ((newline = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, newline);
            pending.erase(0, newline + 1);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            publish_line(line, events);
        }
        if (pending.size() > 1024 * 1024) {
            pending.clear();
        }
    }
    if (!pending.empty()) {
        publish_line(pending, events);
    }
    if (events) {
        finish();
    }
}

void TunnelProcess::publish_line(const std::string& line, bool events) {
    if (line.empty()) {
        return;
    }
    if (!events) {
        if (on_log_) {
            on_log_(line);
        }
        return;
    }
    TunnelEvent event;
    if (parse_tunnel_event(line, event)) {
        if (on_event_) {
            on_event_(event);
        }
    } else if (on_log_) {
        on_log_("隧道代理输出：" + line);
    }
}

void TunnelProcess::finish() {
    if (stopping_ || finished_.exchange(true)) {
        return;
    }
    // stdout closes just before the process object is signalled; without this
    // wait GetExitCodeProcess would sometimes report STILL_ACTIVE.
    DWORD code = 1;
    if (process_ != nullptr) {
        WaitForSingleObject(process_, 2000);
        GetExitCodeProcess(process_, &code);
    }
    exit_code_ = code;
    running_ = false;
    if (!stopping_ && on_exit_) {
        on_exit_(code);
    }
}

}  // namespace chast::host
