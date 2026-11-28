#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include "win/display_mode_guard.h"
#include "win/display_change_lease.h"

using namespace chast;
using namespace std::chrono_literals;
namespace {
struct Shared {
    volatile LONG ready = 0, fail = 0, writes = 0, restores = 0, allow_restore = 1, guard_pid = 0;
    LONG stage = 0;
    DWORD width = 1920, height = 1080;
    DWORD adapter = 1;
};
struct Handle {
    HANDLE value = nullptr;
    Handle() = default;
    explicit Handle(HANDLE h) : value(h) {}
    ~Handle() { if (value) CloseHandle(value); }
    Handle(const Handle&) = delete;
};
std::wstring self() {
    wchar_t path[32768]{};
    GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    return path;
}
void check(bool value, const char* message) {
    std::printf("%s %s\n", value ? "ok  " : "FAIL", message);
    if (!value) throw std::runtime_error(message);
}
template<class Predicate> bool until(Predicate predicate, std::chrono::milliseconds budget = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    do { if (predicate()) return true; Sleep(10); } while (std::chrono::steady_clock::now() < deadline);
    return false;
}
struct MemoryBackend final : IDisplayModeBackend {
    Handle section, mutex;
    Shared* state = nullptr;
    std::wstring device;
    bool owner = false;
    MemoryBackend(const std::wstring& name, bool create, bool writer) : owner(writer) {
        section.value = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), name.c_str())
                               : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
        mutex.value = CreateMutexW(nullptr, FALSE, (name + L"-mutex").c_str());
        if (section.value) state = static_cast<Shared*>(MapViewOfFile(section.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
        if (!state || !mutex.value) throw std::runtime_error("cannot open test memory");
        device = L"test-mode-" + name;
        if (create) *state = Shared{};
    }
    ~MemoryBackend() { if (state) UnmapViewOfFile(state); }
    struct Lock {
        HANDLE value;
        explicit Lock(HANDLE h) : value(h) { WaitForSingleObject(value, INFINITE); }
        ~Lock() { ReleaseMutex(value); }
    };
    std::vector<DisplayInfo> displays() override {
        Lock lock(mutex.value);
        DisplayInfo out;
        out.device_name = device; out.adapter_luid = {state->adapter, 1};
        out.width = state->width; out.height = state->height;
        out.rect = {0, 0, static_cast<LONG>(out.width), static_cast<LONG>(out.height)};
        return {out};
    }
    bool query(const std::wstring& name, DWORD index, DEVMODEW& mode, std::string*) override {
        Lock lock(mutex.value);
        if (name != device || index != ENUM_CURRENT_SETTINGS) return false;
        mode = {}; mode.dmSize = sizeof(mode);
        mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_POSITION | DM_DISPLAYORIENTATION | DM_BITSPERPEL;
        mode.dmPelsWidth = state->width; mode.dmPelsHeight = state->height;
        mode.dmBitsPerPel = 32; mode.dmDisplayFrequency = 60;
        return true;
    }
    bool change(const std::wstring& name, const DEVMODEW& mode, std::string* error) override {
        if (name != device) return false;
        if (owner && mode.dmPelsWidth != 1920 && state->stage == 1) {
            InterlockedExchange(&state->ready, 1);
            Sleep(INFINITE); // Supervisor kills only this explicitly created owner.
        }
        {
            Lock lock(mutex.value);
            if (mode.dmPelsWidth == 1920) {
                InterlockedIncrement(&state->restores);
                if (!state->allow_restore) { if (error) *error = "test driver refuses restore"; return false; }
            }
            state->width = mode.dmPelsWidth; state->height = mode.dmPelsHeight;
            InterlockedIncrement(&state->writes);
        }
        if (owner && mode.dmPelsWidth != 1920 && state->stage == 2) {
            InterlockedExchange(&state->ready, 1);
            Sleep(INFINITE);
        }
        return true;
    }
};

int owner_main(const std::wstring& name, const std::wstring& scenario) {
    auto backend = std::make_shared<MemoryBackend>(name, false, true);
    SetEnvironmentVariableW(L"CHAST_MODE_GUARD_TEST_MAP", name.c_str());
    SetEnvironmentVariableW(L"CHAST_MODE_GUARD_TEST_REJECT", scenario == L"reject-ack" ? L"1" : nullptr);
    const auto executable = scenario == L"missing" ? self() + L".absent" : self();
    DisplayModeChange change(backend, [executable](const auto& snapshot, auto* error) {
        return start_display_mode_guard(snapshot, executable, error);
    });
    std::string error;
    if (!change.save(backend->displays()[0], &error)) { InterlockedExchange(&backend->state->fail, 1); return 1; }
    bool written = false;
    const bool applied = change.apply({1280, 720, 60}, &error, &written);
    if (scenario == L"missing" || scenario == L"conflict" || scenario == L"reject-ack" || scenario == L"topology-held") {
        if (applied || written) { InterlockedExchange(&backend->state->fail, 1); return 1; }
        return 0;
    }
    if (!applied || !written) {
        std::printf("owner mode failure: %s\n", error.c_str());
        InterlockedExchange(&backend->state->fail, 1); return 1;
    }
    if (scenario == L"repeat" && !change.apply({800, 600, 60}, &error)) {
        InterlockedExchange(&backend->state->fail, 1); return 1;
    }
    if (scenario == L"normal") {
        if (change.restore(&error) != ModeRestore::Restored) { InterlockedExchange(&backend->state->fail, 1); return 1; }
        return 0;
    }
    if (scenario == L"handoff") return 0; // Active guard destructor transfers recovery via pipe EOF.
    InterlockedExchange(&backend->state->ready, 1);
    Sleep(INFINITE);
    return 0;
}
bool spawn(const std::wstring& name, const std::wstring& scenario, Handle& process) {
    const auto exe = self();
    std::wstring command = L"\"" + exe + L"\" --owner " + name + L" " + scenario;
    STARTUPINFOW startup{}; startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) return false;
    CloseHandle(child.hThread); process.value = child.hProcess;
    return true;
}
void scenario(const std::wstring& kind, unsigned index) {
    const auto name = L"chast-mode-guard-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(index);
    auto backend = std::make_shared<MemoryBackend>(name, true, false);
    backend->state->stage = kind == L"before" ? 1 : kind == L"during" ? 2 : 0;
    Handle owner, guardian;
    Handle topology;
    if (kind == L"topology-held") {
        topology.value = CreateMutexW(nullptr, FALSE, L"Local\\chast-display-privacy-v1");
        check(topology.value && GetLastError() != ERROR_ALREADY_EXISTS, "test owns the existing whole-topology recovery lease");
    }
    struct Cleanup {
        Handle& owner; Handle& guardian; std::shared_ptr<MemoryBackend> backend;
        ~Cleanup() {
            InterlockedExchange(&backend->state->allow_restore, 1);
            if (owner.value && WaitForSingleObject(owner.value, 0) == WAIT_TIMEOUT) { TerminateProcess(owner.value, 99); WaitForSingleObject(owner.value, 3000); }
            if (!guardian.value && backend->state->guard_pid)
                guardian.value = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, backend->state->guard_pid);
            if (guardian.value && WaitForSingleObject(guardian.value, 5000) == WAIT_TIMEOUT) {
                TerminateProcess(guardian.value, 99); WaitForSingleObject(guardian.value, 3000);
            }
        }
    } cleanup{owner, guardian, backend};
    check(spawn(name, kind, owner), "spawn isolated mode owner");
    if (kind == L"missing" || kind == L"normal" || kind == L"reject-ack" || kind == L"handoff" || kind == L"topology-held") {
        check(WaitForSingleObject(owner.value, 6000) == WAIT_OBJECT_0 && !backend->state->fail,
              "owner completes acknowledged recovery or refuses missing helper");
        check(until([&] { return backend->displays()[0].width == 1920; }) &&
              backend->state->writes == (kind == L"normal" || kind == L"handoff" ? 2 : 0),
              "normal exit restores and missing guardian prevents the OS write");
        if (topology.value) { CloseHandle(topology.value); topology.value = nullptr; }
        check(until([] { return DisplayChangeLease::topology(nullptr) != nullptr; }),
              "completed or refused operation releases topology exclusion");
        return;
    }
    check(until([&] { return backend->state->ready || backend->state->fail; }) && !backend->state->fail,
          "guardian acknowledges before owner reaches the selected crash point");
    guardian.value = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, backend->state->guard_pid);
    check(guardian.value != nullptr, "supervisor observes independent guardian process");
    check(!DisplayChangeLease::topology(nullptr), "active mode guardian excludes whole topology changes");
    check(DisplayChangeLease::mode(backend->device + L"-other", nullptr) != nullptr,
          "active mode guardian allows an independent output");
    Handle rival;
    if (kind == L"conflict-owner") {
        check(spawn(name, L"conflict", rival) && WaitForSingleObject(rival.value, 6000) == WAIT_OBJECT_0 && !backend->state->fail,
              "another process cannot replace the active output baseline");
    }
    if (kind == L"external" || kind == L"adapter") {
        MemoryBackend::Lock lock(backend->mutex.value);
        if (kind == L"external") backend->state->width = 1600;
        else backend->state->adapter = 77;
    }
    if (kind == L"retry") InterlockedExchange(&backend->state->allow_restore, 0);
    check(TerminateProcess(owner.value, 23) && WaitForSingleObject(owner.value, 3000) == WAIT_OBJECT_0,
          "terminate only the isolated owner at the crash boundary");
    if (kind == L"retry") {
        check(until([&] { return backend->state->restores >= 2; }) && WaitForSingleObject(guardian.value, 0) == WAIT_TIMEOUT,
              "guardian survives its parent and retries driver refusal");
        check(spawn(name, L"conflict", rival) && WaitForSingleObject(rival.value, 6000) == WAIT_OBJECT_0 && !backend->state->fail,
              "pending guardian retains cross-process ownership");
        check(!DisplayChangeLease::topology(nullptr), "orphan guardian retains topology exclusion throughout recovery retries");
        const auto observed = DisplayChangeLease::observe();
        check(observed.known && observed.modes, "read-only observer sees orphan guardian without a host queue");
        InterlockedExchange(&backend->state->allow_restore, 1);
    }
    check(WaitForSingleObject(guardian.value, 6000) == WAIT_OBJECT_0, "guardian finishes recovery independently");
    DWORD guard_exit = 99;
    check(GetExitCodeProcess(guardian.value, &guard_exit) && guard_exit == 0, "guardian exits successfully after recovery or external-state refusal");
    check(DisplayChangeLease::topology(nullptr) != nullptr, "completed guardian releases topology exclusion after parent death");
    const auto width = backend->displays()[0].width;
    check(width == (kind == L"external" ? 1600u : kind == L"adapter" ? 1280u : 1920u),
          "crash recovery restores only its own unchanged output state");
    check(backend->state->writes == (kind == L"before" ? 0 : kind == L"external" || kind == L"adapter" ? 1 : kind == L"repeat" ? 3 : 2),
          "recovery does not repeat or invent display writes");
}
} // namespace
int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 2 && std::wstring(argv[1]) == L"--coordination") { scenario(L"topology-held", 100); return 0; }
        if (argc == 4 && std::wstring(argv[1]) == L"--owner") return owner_main(argv[2], argv[3]);
        if (argc > 1 && std::wstring(argv[1]) == L"--mode") {
            wchar_t name[256]{};
            if (!GetEnvironmentVariableW(L"CHAST_MODE_GUARD_TEST_MAP", name, 256)) return 2;
            wchar_t reject[4]{};
            if (GetEnvironmentVariableW(L"CHAST_MODE_GUARD_TEST_REJECT", reject, 4)) return 3;
            auto backend = std::make_shared<MemoryBackend>(name, false, false);
            InterlockedExchange(&backend->state->guard_pid, static_cast<LONG>(GetCurrentProcessId()));
            return run_display_mode_guard(argc, argv, backend);
        }
        unsigned index = 0;
        for (const auto* kind : {L"missing", L"reject-ack", L"normal", L"handoff", L"before", L"during", L"after", L"repeat", L"external", L"adapter", L"retry", L"conflict-owner", L"topology-held"}) {
            std::printf("\nscenario %ls\n", kind); scenario(kind, ++index);
        }
        std::puts("mode guardian scenarios: 13/13 PASS");
        return 0;
    } catch (const std::exception& error) { std::printf("FAIL %s\n", error.what()); return 1; }
}
