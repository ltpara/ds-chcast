#define NOMINMAX
#include "win/display_mode_guard.h"
#include "win/display_change_lease.h"

#include <array>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <cstring>
#include <filesystem>
#include <limits>
#include <thread>
#include <utility>

namespace chast {
namespace {
struct Handle {
    HANDLE value = nullptr;
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    void reset(HANDLE handle = nullptr) {
        if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
        value = handle;
    }
};
struct Message {
    uint32_t magic = 0x434d4731; // CMG1, private inherited pipe only
    uint32_t action = 1; // update or disarm
    uint64_t sequence = 0;
    wchar_t device[256]{};
    LUID adapter{};
    uint32_t rotation = 0;
    uint32_t has_pending = 0;
    DEVMODEW original{}, expected{}, pending{};
};
struct Ack { uint32_t magic = 0x434d4131; uint32_t accepted = 0; uint64_t sequence = 0; };

bool fail(std::string* error, const std::string& text) {
    if (error) *error = text;
    return false;
}
bool write_bytes(HANDLE pipe, const void* data, DWORD size) {
    DWORD sent = 0;
    return WriteFile(pipe, data, size, &sent, nullptr) && sent == size;
}
bool read_bytes(HANDLE pipe, void* data, DWORD size) {
    auto* out = static_cast<BYTE*>(data);
    while (size) {
        DWORD got = 0;
        if (!ReadFile(pipe, out, size, &got, nullptr) || !got) return false;
        out += got; size -= got;
    }
    return true;
}
bool parse_handle(const wchar_t* text, HANDLE* out) {
    if (!text || !*text) return false;
    uintptr_t value = 0;
    for (const auto* p = text; *p; ++p) {
        if (*p < L'0' || *p > L'9' || value > (std::numeric_limits<uintptr_t>::max() - (*p - L'0')) / 10)
            return false;
        value = value * 10 + (*p - L'0');
    }
    if (!value || value == std::numeric_limits<uintptr_t>::max()) return false;
    *out = reinterpret_cast<HANDLE>(value);
    return true;
}
Message encode(const DisplayModeSnapshot& snapshot, uint64_t sequence) {
    Message message;
    message.sequence = sequence;
    std::copy(snapshot.target.device_name.begin(), snapshot.target.device_name.end(), message.device);
    message.adapter = snapshot.target.adapter_luid;
    message.rotation = snapshot.target.rotation_degrees;
    message.has_pending = snapshot.has_pending;
    message.original = snapshot.original;
    message.expected = snapshot.expected;
    message.pending = snapshot.pending;
    return message;
}
bool decode(const Message& message, DisplayModeSnapshot& snapshot) {
    const auto end = std::find(std::begin(message.device), std::end(message.device), L'\0');
    if (message.magic != 0x434d4731 || message.action != 1 || end == std::end(message.device) ||
        message.has_pending > 1) return false;
    snapshot.target.device_name.assign(message.device, end);
    snapshot.target.adapter_luid = message.adapter;
    snapshot.target.rotation_degrees = message.rotation;
    snapshot.original = message.original;
    snapshot.expected = message.expected;
    snapshot.pending = message.pending;
    snapshot.has_pending = message.has_pending != 0;
    return valid_display_mode_snapshot(snapshot);
}

class ProcessGuard final : public IDisplayModeGuard {
public:
    std::unique_ptr<DisplayChangeLease> lease;
    Handle child, writer, reader;
    uint64_t sequence = 0;
    ~ProcessGuard() override = default; // EOF transfers recovery to the child.
    bool send(const Message& message, std::string* error) {
        if (!child.value || WaitForSingleObject(child.value, 0) != WAIT_TIMEOUT)
            return fail(error, "display mode guardian is unavailable");
        // A single bounded request is smaller than the pipe buffer, and the
        // previous request was acknowledged. Never fill an unresponsive pipe.
        if (!write_bytes(writer.value, &message, sizeof(message)))
            return fail(error, "cannot send display mode recovery snapshot");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            DWORD available = 0;
            if (!PeekNamedPipe(reader.value, nullptr, 0, nullptr, &available, nullptr)) break;
            if (available >= sizeof(Ack)) {
                Ack ack;
                if (read_bytes(reader.value, &ack, sizeof(ack)) && ack.magic == 0x434d4131 &&
                    ack.accepted == 1 && ack.sequence == message.sequence) return true;
                break;
            }
            if (WaitForSingleObject(child.value, 10) != WAIT_TIMEOUT) break;
        }
        return fail(error, "display mode guardian did not acknowledge recovery state");
    }
    bool update(const DisplayModeSnapshot& snapshot, std::string* error) override {
        if (!valid_display_mode_snapshot(snapshot) || sequence == UINT64_MAX)
            return fail(error, "invalid display mode recovery snapshot");
        return send(encode(snapshot, ++sequence), error);
    }
    void disarm() override {
        Message message;
        message.action = 2; message.sequence = ++sequence;
        send(message, nullptr);
        writer.reset();
        // The output lease must be released before the next owner can arm.
        if (child.value) WaitForSingleObject(child.value, 5000);
    }
};
} // namespace

std::unique_ptr<IDisplayModeGuard> start_display_mode_guard(const DisplayModeSnapshot& snapshot,
    const std::wstring& executable, std::string* error) {
    if (!valid_display_mode_snapshot(snapshot)) { fail(error, "invalid display mode recovery snapshot"); return {}; }
    auto lease = DisplayChangeLease::mode(snapshot.target.device_name, error);
    if (!lease) return {};
    Handle parent(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId()));
    Handle child_read, child_write;
    auto guard = std::make_unique<ProcessGuard>();
    guard->lease = std::move(lease);
    if (!parent.value || !CreatePipe(&child_read.value, &guard->writer.value, nullptr, 8192) ||
        !CreatePipe(&guard->reader.value, &child_write.value, nullptr, 8192)) {
        fail(error, "cannot create display mode recovery channel"); return {};
    }
    const auto& lease_handles = guard->lease->handles();
    const std::array<HANDLE, 5> originals = {parent.value, child_read.value, child_write.value, lease_handles[0], lease_handles[1]};
    const std::array<DWORD, 5> rights = {SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, GENERIC_READ, GENERIC_WRITE, SYNCHRONIZE, SYNCHRONIZE};
    std::array<Handle, 5> inherited;
    std::array<HANDLE, 5> handles{};
    for (size_t i = 0; i < handles.size(); ++i) {
        if (!DuplicateHandle(GetCurrentProcess(), originals[i], GetCurrentProcess(), &inherited[i].value,
                             rights[i], TRUE, 0)) {
            fail(error, "cannot duplicate display mode recovery handles"); return {};
        }
        handles[i] = inherited[i].value;
    }
    std::wstring command = L"\"" + executable + L"\" --mode";
    for (HANDLE handle : handles) command += L" " + std::to_wstring(reinterpret_cast<uintptr_t>(handle));
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<BYTE> attributes(bytes);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) {
        fail(error, "cannot initialize display mode recovery process"); return {};
    }
    const bool ready = UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        handles.data(), sizeof(handles), nullptr, nullptr) != FALSE;
    BOOL in_job = FALSE;
    IsProcessInJob(GetCurrentProcess(), nullptr, &in_job);
    PROCESS_INFORMATION process{};
    const bool started = ready && CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | (in_job ? CREATE_BREAKAWAY_FROM_JOB : 0),
        nullptr, nullptr, &startup.StartupInfo, &process);
    const auto create_error = GetLastError();
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    if (!started) { fail(error, "cannot start display mode guardian (" + std::to_string(create_error) + ")"); return {}; }
    CloseHandle(process.hThread);
    guard->child.reset(process.hProcess);
    // Parent copies must not keep the child endpoint alive after a failure.
    child_read.reset(); child_write.reset();
    for (auto& handle : inherited) handle.reset();
    if (!guard->update(snapshot, error)) return {};
    return guard;
}

std::unique_ptr<IDisplayModeGuard> make_display_mode_guard(const DisplayModeSnapshot& snapshot, std::string* error) {
    wchar_t exe[32768]{};
    const auto size = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    if (!size || size == std::size(exe)) { fail(error, "cannot locate display mode guardian"); return {}; }
    return start_display_mode_guard(snapshot,
        (std::filesystem::path(exe).parent_path() / L"chast-display-guard.exe").wstring(), error);
}

int run_display_mode_guard(int argc, wchar_t** argv, std::shared_ptr<IDisplayModeBackend> backend) {
    if (argc != 7 || std::wstring(argv[1]) != L"--mode") return 2;
    std::array<Handle, 5> handles;
    for (size_t i = 0; i < handles.size(); ++i) if (!parse_handle(argv[i + 2], &handles[i].value)) return 2;
    DWORD parent_session = 0, own_session = 0;
    const auto parent_pid = GetProcessId(handles[0].value);
    if (!parent_pid || !ProcessIdToSessionId(parent_pid, &parent_session) ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &own_session) || parent_session != own_session ||
        GetFileType(handles[1].value) != FILE_TYPE_PIPE || GetFileType(handles[2].value) != FILE_TYPE_PIPE) return 2;
    DisplayModeSnapshot saved;
    bool armed = false;
    uint64_t sequence = 0;
    Message message;
    while (read_bytes(handles[1].value, &message, sizeof(message))) {
        Ack ack;
        ack.sequence = message.sequence;
        if (message.magic != 0x434d4731 || message.sequence != sequence + 1) break;
        if (message.action == 2 && armed) {
            ack.accepted = 1;
            write_bytes(handles[2].value, &ack, sizeof(ack));
            return 0;
        }
        DisplayModeSnapshot next;
        if (!decode(message, next) || (armed &&
            (next.target.device_name != saved.target.device_name ||
             next.target.adapter_luid.HighPart != saved.target.adapter_luid.HighPart ||
             next.target.adapter_luid.LowPart != saved.target.adapter_luid.LowPart ||
             std::memcmp(&next.original, &saved.original, sizeof(DEVMODEW)) != 0))) break;
        saved = std::move(next); armed = true; sequence = message.sequence;
        ack.accepted = 1;
        if (!write_bytes(handles[2].value, &ack, sizeof(ack))) break;
    }
    // Parent death or channel loss transfers ownership. Failed reads/writes do
    // not discard the last acknowledged snapshot. No arbitrary PID/path input.
    if (!armed) return 3;
    for (;;) {
        std::string error;
        const auto result = DisplayModeChange::recover(saved, backend, &error);
        if (result != ModeRestore::Failed) return 0;
        Sleep(500);
    }
}
} // namespace chast
