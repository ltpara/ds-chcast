#include "win/persistent_display_mode.h"
#include "win/display_topology_store.h"
#include <cstdio>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include "display_recovery_identity_fixture.h"

namespace {
int failures = 0;
void require(bool value, const char* message) {
    std::printf("%s %s\n", value ? "ok  " : "FAIL", message);
    if (!value) { ++failures; throw std::runtime_error(message); }
}
DEVMODEW mode(DWORD width, DWORD height) {
    DEVMODEW m{}; m.dmSize = sizeof(m);
    m.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL | DM_POSITION | DM_DISPLAYORIENTATION;
    m.dmPelsWidth = width; m.dmPelsHeight = height; m.dmDisplayFrequency = 60; m.dmBitsPerPel = 32;
    m.dmPosition.x = 1920; return m;
}
struct State {
    DEVMODEW current{}, saved{};
    volatile LONG ready = 0, guard_pid = 0, guardian_launches = 0, writes = 0, current_writes = 0, saved_writes = 0, recoveries = 0;
    volatile LONG deny_restore = 0, deny_saved = 0, deny_saved_query = 0, replaced = 0, fault = 0, hook = 0, owner_reads_failed = 0;
    volatile LONG saved_query_calls = 0, unstable_saved_observation = 0;
};
State* state = nullptr;
HANDLE mutex = nullptr;
bool owner_process = false;
struct Lock { Lock() { WaitForSingleObject(mutex, INFINITE); } ~Lock() { ReleaseMutex(mutex); } };
struct Handle { HANDLE value = nullptr; ~Handle() { if (value) CloseHandle(value); } };
struct StoreEnvironment {
    std::wstring root, previous_local_app_data;
    bool had_previous = false;
    bool create() {
        wchar_t temp[32768]{};
        const DWORD temp_size = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
        if (!temp_size || temp_size >= std::size(temp)) return false;
        root = (std::filesystem::path(temp) /
            (L"chast-persistent-mode-store-" + std::to_wstring(GetCurrentProcessId()))).wstring();
        if (!CreateDirectoryW(root.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
        wchar_t previous[32768]{};
        const DWORD previous_size = GetEnvironmentVariableW(L"LOCALAPPDATA", previous,
            static_cast<DWORD>(std::size(previous)));
        if (previous_size && previous_size < std::size(previous)) {
            previous_local_app_data.assign(previous, previous_size);
            had_previous = true;
        }
        return SetEnvironmentVariableW(L"LOCALAPPDATA", root.c_str()) != FALSE;
    }
    ~StoreEnvironment() {
        if (root.empty()) return;
        const auto directory = std::filesystem::path(root) / L"Chast" / L"DisplayRecovery";
        for (const auto* name : {L"persistent-mode.pending", L"persistent-mode.pending.last",
                                 L"display-topology.pending", L"display-topology.pending.last"}) {
            const auto path = directory / name;
            DeleteFileW(path.c_str());
            RemoveDirectoryW(path.c_str());
        }
        RemoveDirectoryW(directory.c_str());
        RemoveDirectoryW(directory.parent_path().c_str());
        RemoveDirectoryW(root.c_str());
        SetEnvironmentVariableW(L"LOCALAPPDATA",
            had_previous ? previous_local_app_data.c_str() : nullptr);
    }
};
void checkpoint(LONG stage) {
    if (owner_process && state->hook == stage) { InterlockedExchange(&state->ready, 1); Sleep(INFINITE); }
}
void kill_guard() {
    Handle guard; guard.value = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, state->guard_pid);
    require(guard.value && TerminateProcess(guard.value, 0) && WaitForSingleObject(guard.value, 3000) == WAIT_OBJECT_0,
            "terminate only the test guardian with an unconfirmed zero exit code");
}
BOOL WINAPI test_signal_event(HANDLE event) {
    if (state && owner_process) {
        checkpoint(6);
        if (state->hook == 9) { InterlockedExchange(&state->hook, 0); kill_guard(); }
    }
    return SetEvent(event);
}
class Backend final : public chast::PersistentDisplayModeBackend {
public:
    bool identity(const std::wstring&, chast::PersistentModeIdentity& value, std::string* error) override {
        if (state->fault == 12) { if (error) *error = "memory monitor unavailable"; return false; }
        value.monitor = state->replaced ? L"VIRTUAL#replacement" : L"VIRTUAL#persistent-test";
        value.adapter = {1, 0};
        if (owner_process && state->guard_pid &&
            ((state->hook == 7 && state->current_writes == 0) || (state->hook == 8 && state->current_writes == 1))) {
            InterlockedExchange(&state->hook, 0); kill_guard();
        }
        return true;
    }
    bool query(const std::wstring&, DWORD index, DEVMODEW& value, std::string* error) override {
        if (!owner_process && index == ENUM_REGISTRY_SETTINGS && state->deny_saved_query) {
            if (error) *error = "saved profile temporarily unavailable"; return false;
        }
        if (owner_process && ((state->fault == 5 && state->current_writes) || (state->fault == 6 && state->saved_writes)) &&
            !InterlockedExchange(&state->owner_reads_failed, 1)) {
            if (error) *error = "memory readback unavailable"; return false;
        }
        {
            Lock lock;
            if (index == ENUM_CURRENT_SETTINGS) value = state->current;
            else if (index == ENUM_REGISTRY_SETTINGS) value = state->saved;
            else if (index == 0) { value = mode(2560, 1440); if (state->fault == 13) value.dmBitsPerPel = 16; }
            else return false;
            if (index == ENUM_REGISTRY_SETTINGS && state->unstable_saved_observation &&
                InterlockedIncrement(&state->saved_query_calls) >= 2)
                value.dmPelsWidth += 80;
            if (state->fault == 14 && (index == ENUM_CURRENT_SETTINGS || index == ENUM_REGISTRY_SETTINGS))
                value.dmFields |= DM_PANNINGWIDTH;
        }
        if (index == ENUM_REGISTRY_SETTINGS && state->saved_writes) checkpoint(5);
        return true;
    }
    LONG change(const std::wstring&, const DEVMODEW& value, DWORD flags) override {
        require(flags == 0 || flags == (CDS_NORESET | CDS_UPDATEREGISTRY), "runtime and saved settings are written separately");
        require(value.dmFields == (DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL),
                "mode writes never reapply a saved position or orientation");
        require(!value.dmPosition.x && !value.dmPosition.y && !value.dmDisplayOrientation &&
                !value.dmDisplayFlags && !value.dmDisplayFixedOutput && !value.dmDriverExtra,
                "unused mode request fields are zeroed for the Windows API");
        const bool saved = flags != 0;
        const bool restoring = !owner_process || (value.dmPelsWidth != 2560 && value.dmPelsWidth != 1440);
        if (restoring) {
            InterlockedIncrement(&state->recoveries);
            if (state->deny_restore || (saved && state->deny_saved)) return DISP_CHANGE_FAILED;
        }
        if (!restoring) checkpoint(saved ? 3 : 1);
        InterlockedIncrement(&state->writes);
        if (saved) InterlockedIncrement(&state->saved_writes); else InterlockedIncrement(&state->current_writes);
        {
            Lock lock;
            auto& target = saved ? state->saved : state->current;
            if (!restoring && (state->fault == 1 || (state->fault == 2 && saved))) return DISP_CHANGE_SUCCESSFUL;
            target.dmPelsWidth = value.dmPelsWidth; target.dmPelsHeight = value.dmPelsHeight;
            target.dmDisplayFrequency = value.dmDisplayFrequency; target.dmBitsPerPel = value.dmBitsPerPel;
            if (!restoring && ((state->fault == 7 && !saved) || (state->fault == 8 && saved))) target.dmPelsWidth = 2400;
            if (!restoring && state->fault == 9 && saved) InterlockedExchange(&state->replaced, 1);
        }
        if (!restoring) {
            checkpoint(saved ? 4 : 2);
            if (state->fault == 3 && saved) return DISP_CHANGE_RESTART;
            if (state->fault == 4 && !saved) return DISP_CHANGE_FAILED;
        }
        return DISP_CHANGE_SUCCESSFUL;
    }
};
}
// The event interception stops only a test parent after its commit decision.
#define SetEvent ::test_signal_event
#include "../src/win/persistent_display_mode.cc"
#undef SetEvent

namespace {
struct Memory {
    Handle section, lock;
    Memory(const std::wstring& name, bool create) {
        section.value = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(State), name.c_str())
                               : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
        lock.value = CreateMutexW(nullptr, FALSE, (name + L"-mutex").c_str()); mutex = lock.value;
        if (section.value) state = static_cast<State*>(MapViewOfFile(section.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(State)));
        require(state && mutex, "open memory-only mode and saved-profile backend");
        if (create) {
            *state = {}; state->current = mode(1920, 1080); state->saved = mode(1600, 900);
            state->saved.dmPosition.x = -1600;
        }
    }
    ~Memory() { if (state) UnmapViewOfFile(state); state = nullptr; mutex = nullptr; }
};
std::wstring self_path() { wchar_t path[32768]{}; GetModuleFileNameW(nullptr, path, 32768); return path; }
template<class F> bool until(F predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(7);
    do { if (predicate()) return true; Sleep(10); } while (std::chrono::steady_clock::now() < deadline);
    return false;
}
bool journal_ends_in_terminal(const std::wstring& path) {
    Handle file;
    file.value = CreateFileW(path.c_str(), GENERIC_READ | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file.value == INVALID_HANDLE_VALUE) { file.value = nullptr; return false; }
    std::vector<chast::DisplayTopologyRecord> records;
    bool partial = false;
    return chast::load_display_topology_records(file.value, records, &partial, nullptr) &&
        !records.empty() && records.back().kind == chast::DisplayTopologyRecordKind::Terminal;
}
void verify_semantic_decoder(const std::wstring& path, const std::wstring& scenario_name) {
    std::string error;
    Handle file;
    file.value = chast::open_display_topology_store(path, &error);
    require(file.value != INVALID_HANDLE_VALUE, "open isolated CPM1 journal for read-only semantic decoding");
    std::vector<chast::DisplayTopologyRecord> records;
    bool partial = false;
    require(chast::load_display_topology_records(file.value, records, &partial, &error) && !partial &&
            !records.empty() && records.back().kind == chast::DisplayTopologyRecordKind::PersistentMode,
        "read the complete active DPM1 payload without changing the journal");
    const auto payload = records.back().payload;
    chast::PersistentDisplayModeSemantics semantics;
    require(chast::decode_persistent_display_mode_semantics(payload, semantics, &error),
        "decode CPM1 into a normalized, read-only semantic snapshot");
    const uint32_t expected_intents = scenario_name == L"all-dead-saved" ||
        scenario_name == L"all-dead-retained" ? 3u : 1u;
    require(semantics.device == L"memory-display" && semantics.monitor == L"VIRTUAL#persistent-test" &&
            semantics.adapter.HighPart == 0 && semantics.adapter.LowPart == 1,
        "normalize the device, monitor and adapter identity");
    require(semantics.original[0].width == 1920 && semantics.original[0].height == 1080 &&
            semantics.original[1].width == 1600 && semantics.original[1].height == 900 &&
            semantics.original[1].position_x == -1600 &&
            semantics.wanted[0].width == 2560 && semantics.wanted[0].height == 1440 &&
            semantics.wanted[1].width == 2560 && semantics.wanted[1].height == 1440 &&
            semantics.wanted[1].position_x == -1600,
        "normalize runtime and saved original/wanted values including saved layout fields");
    require(semantics.write_intent_mask == expected_intents && semantics.skipped_mask == 0 &&
            semantics.restored_mask == 0 && semantics.outcome == 0 &&
            semantics.retained == (scenario_name == L"all-dead-retained"),
        "normalize CPM1 intent and recovery progress without inventing completion");
    chast::PersistentModeObservedPlanes observed;
    observed.planes[0].width = 1;
    const LONG writes_before_observation = state->writes;
    require(chast::observe_persistent_display_mode_planes(semantics, observed, &error,
                std::make_shared<Backend>()) &&
            observed.planes[0].width == state->current.dmPelsWidth &&
            observed.planes[0].height == state->current.dmPelsHeight &&
            observed.planes[1].width == state->saved.dmPelsWidth &&
            observed.planes[1].height == state->saved.dmPelsHeight &&
            state->writes == writes_before_observation,
        "observe runtime and saved registry planes independently with stable identity and no display writes");
    state->replaced = 1;
    observed.planes[0].width = 1;
    const bool rejected_replaced_identity = !chast::observe_persistent_display_mode_planes(
        semantics, observed, &error, std::make_shared<Backend>());
    state->replaced = 0;
    require(rejected_replaced_identity && observed.planes[0].width == 0 && observed.planes[1].width == 0 &&
            state->writes == writes_before_observation,
        "a changed monitor identity rejects the observation and clears both planes");
    state->deny_saved_query = 1;
    observed.planes[0].width = 1;
    const bool rejected_incomplete_sample = !chast::observe_persistent_display_mode_planes(
        semantics, observed, &error, std::make_shared<Backend>());
    state->deny_saved_query = 0;
    require(rejected_incomplete_sample && observed.planes[0].width == 0 && observed.planes[1].width == 0 &&
            state->writes == writes_before_observation,
        "a saved-plane read failure publishes neither a partial runtime value nor a write");
    state->saved_query_calls = 0;
    state->unstable_saved_observation = 1;
    observed.planes[0].width = 1;
    const bool rejected_unstable_sample = !chast::observe_persistent_display_mode_planes(
        semantics, observed, &error, std::make_shared<Backend>());
    state->unstable_saved_observation = 0;
    require(rejected_unstable_sample && observed.planes[0].width == 0 && observed.planes[1].width == 0 &&
            state->writes == writes_before_observation,
        "a saved mode that changes between complete samples invalidates both plane observations");
    state->fault = 14;
    observed.planes[0].width = 1;
    const bool rejected_unknown_fields = !chast::observe_persistent_display_mode_planes(
        semantics, observed, &error, std::make_shared<Backend>());
    state->fault = 0;
    require(rejected_unknown_fields && observed.planes[0].width == 0 && observed.planes[1].width == 0 &&
            state->writes == writes_before_observation,
        "unsupported DEVMODE field bits cannot be silently dropped by the read-only projection");
    std::vector<chast::DisplayTopologyRecord> after_decode;
    require(chast::load_display_topology_records(file.value, after_decode, &partial, &error) && !partial &&
            !after_decode.empty() && after_decode.back().payload == payload,
        "semantic decoding leaves the on-disk journal bytes unchanged");

    auto truncated = payload;
    truncated.pop_back();
    semantics.device = L"must-be-cleared";
    require(!chast::decode_persistent_display_mode_semantics(truncated, semantics, &error) &&
            semantics.device.empty() && !error.empty(),
        "truncated DPM1 payload is rejected and does not publish partial semantics");
    auto wrong_magic = payload;
    wrong_magic[0] ^= 0x80;
    require(!chast::decode_persistent_display_mode_semantics(wrong_magic, semantics, &error) &&
            semantics.device.empty(), "unknown DPM1 magic is rejected fail-closed");
    chast::PersistentModeDiskRecord malformed{};
    require(payload.size() == sizeof(malformed), "test payload matches the current DPM1 record size");
    std::memcpy(&malformed, payload.data(), sizeof(malformed));
    malformed.outcome = 99;
    std::vector<uint8_t> invalid_outcome(sizeof(malformed));
    std::memcpy(invalid_outcome.data(), &malformed, sizeof(malformed));
    require(!chast::decode_persistent_display_mode_semantics(invalid_outcome, semantics, &error) &&
            semantics.device.empty(), "out-of-range CPM1 result is rejected rather than normalized");
}
chast::PersistentModeSemanticValue mode_semantic_for_test(const DEVMODEW& value) {
    chast::PersistentModeSemanticValue semantic;
    semantic.fields = value.dmFields & (DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY |
        DM_BITSPERPEL | DM_POSITION | DM_DISPLAYORIENTATION | DM_DISPLAYFLAGS | DM_DISPLAYFIXEDOUTPUT);
    semantic.width = value.dmPelsWidth;
    semantic.height = value.dmPelsHeight;
    semantic.refresh_hz = value.dmDisplayFrequency;
    semantic.bits_per_pixel = value.dmBitsPerPel;
    semantic.position_x = value.dmPosition.x;
    semantic.position_y = value.dmPosition.y;
    semantic.orientation = value.dmDisplayOrientation;
    semantic.display_flags = value.dmDisplayFlags;
    semantic.fixed_output = value.dmDisplayFixedOutput;
    return semantic;
}
void conditional_plane_write_tests() {
    using Result = chast::PersistentModePlaneWriteResult;
    const auto fixture_name = [](const wchar_t* suffix) {
        return L"chast-mode-plane-write-" + std::to_wstring(GetCurrentProcessId()) + L"-" + suffix;
    };
    const auto semantics = [] {
        chast::PersistentDisplayModeSemantics value;
        value.device = L"memory-display";
        value.monitor = L"VIRTUAL#persistent-test";
        value.adapter = {1, 0};
        return value;
    };
    std::string error;
    {
        Memory memory(fixture_name(L"runtime"), true);
        owner_process = false;
        const auto before = mode_semantic_for_test(state->current);
        const auto target = mode_semantic_for_test(mode(2560, 1440));
        Result result = Result::Failed;
        LONG status = DISP_CHANGE_FAILED;
        require(chast::conditionally_write_persistent_display_mode_plane(semantics(), 0, before, target,
                result, &status, &error, std::make_shared<Backend>()) &&
            result == Result::Submitted && status == DISP_CHANGE_SUCCESSFUL && state->current.dmPelsWidth == 2560 &&
            state->saved.dmPelsWidth == 1600 && state->current_writes == 1 && state->saved_writes == 0 &&
            state->current.dmPosition.x == before.position_x,
            "conditional runtime write confirms only size/rate/depth and preserves both saved mode and layout");
    }
    {
        Memory memory(fixture_name(L"saved"), true);
        owner_process = false;
        const auto before = mode_semantic_for_test(state->saved);
        auto wanted_mode = mode(2560, 1440);
        wanted_mode.dmPosition.x = -1600;
        const auto target = mode_semantic_for_test(wanted_mode);
        Result result = Result::Failed;
        LONG status = DISP_CHANGE_FAILED;
        require(chast::conditionally_write_persistent_display_mode_plane(semantics(), 1, before, target,
                result, &status, &error, std::make_shared<Backend>()) &&
            result == Result::Submitted && status == DISP_CHANGE_SUCCESSFUL && state->saved.dmPelsWidth == 2560 &&
            state->current.dmPelsWidth == 1920 && state->saved_writes == 1 && state->current_writes == 0 &&
            state->saved.dmPosition.x == -1600,
            "conditional saved-plane write uses the registry-only flags and preserves runtime mode and layout");
    }
    {
        Memory memory(fixture_name(L"already-target"), true);
        owner_process = false;
        state->current = mode(2560, 1440);
        const auto before = mode_semantic_for_test(mode(1920, 1080));
        const auto target = mode_semantic_for_test(state->current);
        Result result = Result::Failed;
        LONG status = DISP_CHANGE_FAILED;
        require(chast::conditionally_write_persistent_display_mode_plane(semantics(), 0, before, target,
                result, &status, &error, std::make_shared<Backend>()) &&
            result == Result::AlreadyTarget && state->writes == 0,
            "an already-restored mode plane is adopted without issuing another write");
    }
    {
        Memory memory(fixture_name(L"mismatch"), true);
        owner_process = false;
        const auto wrong_before = mode_semantic_for_test(mode(1600, 900));
        const auto target = mode_semantic_for_test(mode(2560, 1440));
        Result result = Result::Failed;
        LONG status = DISP_CHANGE_FAILED;
        require(!chast::conditionally_write_persistent_display_mode_plane(semantics(), 0, wrong_before, target,
                result, &status, &error, std::make_shared<Backend>()) &&
            result == Result::Rejected && state->writes == 0,
            "an intervening runtime mode change rejects the intent before any write");
    }
    {
        Memory memory(fixture_name(L"failed"), true);
        owner_process = true;
        state->fault = 1;
        const auto before = mode_semantic_for_test(state->current);
        const auto target = mode_semantic_for_test(mode(2560, 1440));
        Result result = Result::Submitted;
        LONG status = DISP_CHANGE_FAILED;
        require(!chast::conditionally_write_persistent_display_mode_plane(semantics(), 0, before, target,
                result, &status, &error, std::make_shared<Backend>()) &&
            result == Result::Failed && status == DISP_CHANGE_SUCCESSFUL && state->current.dmPelsWidth == 1920,
            "a successful API return without the target readback remains an unconfirmed failed action");
        owner_process = false;
    }
    {
        Memory memory(fixture_name(L"unexpected"), true);
        owner_process = true;
        state->fault = 7;
        const auto before = mode_semantic_for_test(state->current);
        const auto target = mode_semantic_for_test(mode(2560, 1440));
        Result result = Result::Submitted;
        LONG status = DISP_CHANGE_FAILED;
        require(!chast::conditionally_write_persistent_display_mode_plane(semantics(), 0, before, target,
                result, &status, &error, std::make_shared<Backend>()) &&
            result == Result::Rejected && state->current.dmPelsWidth == 2400,
            "an unexpected post-write mode is rejected for independent recovery review");
        owner_process = false;
    }
}
int owner(const std::wstring& name, const std::wstring& scenario) {
    Memory memory(name, false); owner_process = true;
    SetEnvironmentVariableW(L"CHAST_PERSISTENT_MODE_TEST_MAP", name.c_str());
    auto lease = chast::DisplayChangeLease::topology(nullptr);
    require(lease != nullptr, "persistent preparation owns the topology");
    std::string error;
    const bool absent = scenario == L"missing-helper" || scenario == L"unchanged";
    const bool ok = chast::set_persistent_display_mode(L"memory-display",
        {scenario == L"unsupported" ? 3840u : 2560u, 1440, scenario == L"default-rate" ? 0u : 60u},
        *lease, &error, std::make_shared<Backend>(), absent ? self_path() + L".missing" : self_path());
    const bool expected = scenario == L"success" || scenario == L"default-rate" || scenario == L"unchanged" ||
        scenario == L"runtime-already" || scenario == L"saved-already" || scenario == L"saved-rotation";
    if (ok != expected) std::printf("detail: %s\n", error.c_str());
    require(ok == expected, "persistent preparation reports verified completion only");
    if (!ok) require(!error.empty(), "persistent preparation failure retains a reason");
    return 0;
}
void scenario(const std::wstring& name, unsigned index) {
    std::string error;
    const auto map = L"chast-persistent-mode-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(index);
    Memory memory(map, true);
    const std::vector<std::wstring> faults = {L"success", L"no-effect", L"runtime-only", L"restart", L"write-failed",
        L"runtime-read-failed", L"saved-read-failed", L"external-runtime", L"external-saved", L"replacement"};
    const auto fault = std::find(faults.begin(), faults.end(), name);
    if (fault != faults.end()) state->fault = LONG(fault - faults.begin());
    if (name == L"unavailable") state->fault = 12;
    if (name == L"unsupported-depth") state->fault = 13;
    if (name == L"unchanged" || name == L"runtime-already") state->current = mode(2560, 1440);
    if (name == L"unchanged" || name == L"saved-already") { state->saved = mode(2560, 1440); state->saved.dmPosition.x = -1600; }
    if (name == L"saved-rotation") state->saved.dmDisplayOrientation = DMDO_90;
    const std::vector<std::wstring> hooks = {L"", L"before-runtime", L"after-runtime", L"before-saved", L"after-saved", L"before-commit", L"after-commit",
        L"guard-before-write", L"guard-after-runtime", L"guard-after-commit"};
    const auto hook = std::find(hooks.begin(), hooks.end(), name);
    if (hook != hooks.end()) state->hook = LONG(hook - hooks.begin());
    const bool both_dead = name == L"all-dead-runtime" || name == L"all-dead-saved" ||
        name == L"all-dead-retained" || name == L"all-dead-corrupt";
    if (name == L"all-dead-runtime" || name == L"all-dead-corrupt") state->hook = 2;
    if (name == L"all-dead-saved") state->hook = 4;
    if (name == L"all-dead-retained") state->hook = 6;
    if (name == L"retry" || name == L"external-retry" || name == L"saved-retry" || name == L"saved-query-retry") state->hook = 4;
    if (name == L"guard-restart") { state->hook = 8; state->deny_restore = 1; }
    if (name == L"guardian-retire-retry") state->hook = 2;
    const bool crash = state->hook > 0 && state->hook <= 6;
    Handle parent, guardian, retirement_blocker;
    struct Cleanup {
        Handle& parent; Handle& guardian;
        ~Cleanup() {
            InterlockedExchange(&state->deny_restore, 0); InterlockedExchange(&state->fault, 0);
            InterlockedExchange(&state->deny_saved, 0); InterlockedExchange(&state->deny_saved_query, 0);
            if (parent.value && WaitForSingleObject(parent.value, 0) == WAIT_TIMEOUT) {
                TerminateProcess(parent.value, 99); WaitForSingleObject(parent.value, 3000);
            }
            if (!guardian.value && state->guard_pid) guardian.value = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, state->guard_pid);
            if (guardian.value && WaitForSingleObject(guardian.value, 4000) == WAIT_TIMEOUT) {
                TerminateProcess(guardian.value, 99); WaitForSingleObject(guardian.value, 3000);
            }
        }
    } cleanup{parent, guardian};
    const auto exe = self_path(); std::wstring command = L"\"" + exe + L"\" --owner " + map + L" " + name;
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION process{};
    require(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process) != FALSE,
            "launch isolated persistent mode owner");
    CloseHandle(process.hThread); parent.value = process.hProcess;
    if (crash) {
        require(until([&] { return state->ready || WaitForSingleObject(parent.value, 0) == WAIT_OBJECT_0; }) && state->ready,
                "owner reaches the selected write or commit boundary");
        guardian.value = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, state->guard_pid);
        require(guardian.value && !chast::DisplayChangeLease::topology(nullptr) &&
                !chast::DisplayChangeLease::mode(L"other-output", nullptr), "independent recovery retains topology-wide exclusion");
        if (name == L"guardian-retire-retry") {
            const auto destination = chast::display_persistent_mode_store_path() + L".last";
            retirement_blocker.value = CreateFileW(destination.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            require(retirement_blocker.value != INVALID_HANDLE_VALUE,
                "hold the prior terminal destination open to force a retirement retry");
        }
        if (both_dead) {
            require(TerminateProcess(guardian.value, 23) && WaitForSingleObject(guardian.value, 3000) == WAIT_OBJECT_0,
                "terminate only the persistent-mode guardian before releasing the owner");
            require(TerminateProcess(parent.value, 23) && WaitForSingleObject(parent.value, 3000) == WAIT_OBJECT_0,
                "terminate the persistent-mode owner and leave only CPM1 disk evidence");
            require(!chast::DisplayChangeLease::topology(nullptr) &&
                    !chast::DisplayChangeLease::mode(L"other-output", nullptr),
                "durable CPM1 state blocks new topology and mode operations after both processes exit");
            const auto path = chast::display_persistent_mode_store_path();
            verify_semantic_decoder(path, name);
            uint8_t original = 0;
            LARGE_INTEGER tail{};
            bool damaged = false;
            if (name == L"all-dead-corrupt") {
                Handle raw;
                raw.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                LARGE_INTEGER size{}; DWORD bytes = 0;
                damaged = raw.value != INVALID_HANDLE_VALUE && GetFileSizeEx(raw.value, &size) && size.QuadPart > 0;
                if (damaged) {
                    tail.QuadPart = size.QuadPart - 1;
                    damaged = SetFilePointerEx(raw.value, tail, nullptr, FILE_BEGIN) &&
                        ReadFile(raw.value, &original, sizeof(original), &bytes, nullptr) && bytes == sizeof(original);
                    const uint8_t corrupt = static_cast<uint8_t>(original ^ 0x40);
                    if (damaged) damaged = SetFilePointerEx(raw.value, tail, nullptr, FILE_BEGIN) &&
                        WriteFile(raw.value, &corrupt, sizeof(corrupt), &bytes, nullptr) && bytes == sizeof(corrupt) &&
                        FlushFileBuffers(raw.value);
                }
                require(damaged, "damage only the isolated CPM1 frame checksum");
                CloseHandle(raw.value); raw.value = nullptr;
                const LONG writes_before = state->writes;
                require(chast::recover_persistent_display_mode_state_at(path, &error,
                            std::make_shared<Backend>()) == chast::PersistentModeRecoveryResult::Failed &&
                        state->writes == writes_before && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES,
                    "corrupt CPM1 recovery fails closed without writing or deleting pending evidence");
                require(!chast::DisplayChangeLease::topology(nullptr),
                    "corrupt CPM1 continues to block a new topology owner");
                raw.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                require(raw.value != INVALID_HANDLE_VALUE && SetFilePointerEx(raw.value, tail, nullptr, FILE_BEGIN) &&
                        WriteFile(raw.value, &original, sizeof(original), &bytes, nullptr) && bytes == sizeof(original) &&
                        FlushFileBuffers(raw.value), "restore the isolated CPM1 corruption probe");
                CloseHandle(raw.value); raw.value = nullptr;
            }
            const LONG writes_before_coordination = state->writes;
            require(chast::recover_persistent_display_mode_state_at(path, &error, std::make_shared<Backend>(), true) ==
                chast::PersistentModeRecoveryResult::Failed && state->writes == writes_before_coordination &&
                GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES,
                "metadata-only coordination never promotes a valid unresolved or retained mode snapshot to a terminal decision");
            ++recovery_identity_fixture::context.boot_id;
            const auto wrong_boot = chast::recover_persistent_display_mode_state_at(path, &error, std::make_shared<Backend>());
            --recovery_identity_fixture::context.boot_id;
            require(wrong_boot == chast::PersistentModeRecoveryResult::Failed && state->writes == writes_before_coordination &&
                GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES,
                "a later boot cannot apply or retire an unresolved identified mode transaction");
            ++recovery_identity_fixture::context.authentication_id;
            const auto wrong_login = chast::recover_persistent_display_mode_state_at(path, &error, std::make_shared<Backend>());
            --recovery_identity_fixture::context.authentication_id;
            require(wrong_login == chast::PersistentModeRecoveryResult::Failed && state->writes == writes_before_coordination &&
                GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES,
                "a different login cannot promote even a retained snapshot without a terminal record");
            const auto result = chast::recover_persistent_display_mode_state_at(path, &error,
                std::make_shared<Backend>());
            const auto expected = name == L"all-dead-retained"
                ? chast::PersistentModeRecoveryResult::Retained
                : chast::PersistentModeRecoveryResult::Restored;
            require(result == expected, "a fresh process recovers or retains persistent modes from the CPM1 disk record");
            require(GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES &&
                    GetFileAttributesW((path + L".last").c_str()) != INVALID_FILE_ATTRIBUTES,
                "new-process recovery retires CPM1 only after a flushed terminal result");
            if (name == L"all-dead-retained") require(state->recoveries == 0,
                "durable commit decision prevents rollback after both original processes exit");
            else require(state->recoveries > 0, "new process performs the pending runtime/profile rollback");
        }
        const bool separate = name == L"saved-retry" || name == L"saved-query-retry";
        const bool retry = name == L"retry" || name == L"external-retry" || separate;
        if (retry && !separate) InterlockedExchange(&state->deny_restore, 1);
        if (name == L"saved-retry") InterlockedExchange(&state->deny_saved, 1);
        if (name == L"saved-query-retry") InterlockedExchange(&state->deny_saved_query, 1);
        if (!both_dead) require(TerminateProcess(parent.value, 23) && WaitForSingleObject(parent.value, 3000) == WAIT_OBJECT_0,
                "terminate only the memory-backed parent");
        if (both_dead) {
            // The independent recovery ran in this supervisor after both original writers exited.
        } else {
        if (name == L"guardian-retire-retry") {
            const auto path = chast::display_persistent_mode_store_path();
            require(until([&] { return journal_ends_in_terminal(path); }) &&
                    WaitForSingleObject(guardian.value, 0) == WAIT_TIMEOUT,
                "guardian durably records its terminal result while retirement is blocked");
            Sleep(600);
            require(GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES,
                "failed retirement leaves the pending journal available for retry");
            CloseHandle(retirement_blocker.value); retirement_blocker.value = nullptr;
        }
        if (retry) {
            require(until([] { return state->recoveries > 0; }) && WaitForSingleObject(guardian.value, 0) == WAIT_TIMEOUT,
                    "guardian retries refused restoration without losing its records");
            if (separate) require(until([] { Lock lock; return state->current.dmPelsWidth == 1920; }),
                    "saved-profile failure does not delay restoration of the usable runtime mode");
            if (name == L"external-retry") { Lock lock; state->saved.dmPelsWidth = 2400; }
            InterlockedExchange(&state->deny_restore, 0);
            InterlockedExchange(&state->deny_saved, 0); InterlockedExchange(&state->deny_saved_query, 0);
        }
        require(WaitForSingleObject(guardian.value, 7000) == WAIT_OBJECT_0, "guardian reaches a confirmed terminal result");
        DWORD code = 0;
        const DWORD expected = name == L"after-commit" ? 14 : name == L"before-runtime" ? 13 : name == L"external-retry" ? 12 : 11;
        require(GetExitCodeProcess(guardian.value, &code) && code == expected,
                "guardian distinguishes retained, unchanged, restored and skipped results");
        }
    } else {
        require(WaitForSingleObject(parent.value, 12000) == WAIT_OBJECT_0, "persistent mode call completes");
        DWORD code = 99;
        require(GetExitCodeProcess(parent.value, &code) && code == 0, "owner verifies its actual success or failure");
        if (name == L"guard-restart") {
            guardian.value = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, state->guard_pid);
            require(state->guardian_launches == 2 && guardian.value && WaitForSingleObject(guardian.value, 0) == WAIT_TIMEOUT &&
                    !chast::DisplayChangeLease::topology(nullptr), "failed parent fallback rearms independent recovery before releasing exclusion");
            InterlockedExchange(&state->deny_restore, 0);
            require(WaitForSingleObject(guardian.value, 7000) == WAIT_OBJECT_0 &&
                    GetExitCodeProcess(guardian.value, &code) && code == 11,
                    "replacement guardian restores the outstanding mode after its parent exits");
        }
    }
    const bool kept = name == L"success" || name == L"default-rate" || name == L"unchanged" ||
        name == L"after-commit" || name == L"guard-after-commit" || name == L"replacement" ||
        name == L"runtime-already" || name == L"saved-already" || name == L"saved-rotation" ||
        name == L"all-dead-retained";
    const DWORD width = kept ? 2560 : name == L"external-runtime" ? 2400 : 1920;
    const DWORD saved = name == L"saved-rotation" ? 1440 : kept ? 2560 : name == L"external-saved" || name == L"external-retry" ? 2400 : 1600;
    {
        Lock lock;
        require(state->current.dmPelsWidth == width && state->saved.dmPelsWidth == saved,
                "runtime and saved modes independently match retention, rollback or external ownership");
        require(state->current.dmPosition.x == 1920 && state->saved.dmPosition.x == -1600 &&
                state->saved.dmDisplayOrientation == (name == L"saved-rotation" ? DWORD(DMDO_90) : DWORD(DMDO_DEFAULT)),
                "persistent mode transaction preserves both layouts");
        if (name == L"saved-rotation") require(state->saved.dmPelsHeight == 2560,
                "saved profile dimensions follow its retained orientation");
    }
    if (name == L"missing-helper" || name == L"unchanged" || name == L"unavailable" || name == L"unsupported" || name == L"unsupported-depth")
        require(state->writes == 0 && state->guard_pid == 0, "preflight refusal and no-op perform no display writes or helper launch");
    if (kept || name == L"before-runtime" || name == L"guard-before-write") require(state->recoveries == 0, "committed or untouched modes never receive a rollback write");
    if (name == L"runtime-already" || name == L"saved-already") require(state->writes == 1,
            "an already matching mode plane is never rewritten");
    require(chast::DisplayChangeLease::topology(nullptr) != nullptr, "completed persistent mode transaction releases its exclusion");
}
}
int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 4 && std::wstring(argv[1]) == L"--owner") return owner(argv[2], argv[3]);
        if (argc == 8 && std::wstring(argv[1]) == L"--persistent-mode") {
            wchar_t name[256]{};
            if (!GetEnvironmentVariableW(L"CHAST_PERSISTENT_MODE_TEST_MAP", name, 256)) return 2;
            Memory memory(name, false); InterlockedExchange(&state->guard_pid, LONG(GetCurrentProcessId()));
            InterlockedIncrement(&state->guardian_launches);
            return chast::run_persistent_display_mode_guard(argc, argv, std::make_shared<Backend>());
        }
        StoreEnvironment store_environment;
        require(store_environment.create(), "redirect persistent mode journals to one isolated temporary profile");
        conditional_plane_write_tests();
        unsigned index = 0;
        for (const auto* name : {L"success", L"no-effect", L"runtime-only", L"restart", L"write-failed", L"runtime-read-failed",
                L"saved-read-failed", L"external-runtime", L"external-saved", L"replacement", L"default-rate", L"missing-helper",
                L"unchanged", L"unavailable", L"unsupported", L"unsupported-depth", L"before-runtime", L"after-runtime",
                L"before-saved", L"after-saved", L"before-commit", L"after-commit", L"retry", L"external-retry",
                L"guard-before-write", L"guard-after-runtime", L"guard-after-commit", L"saved-retry", L"saved-query-retry",
                L"runtime-already", L"saved-already", L"saved-rotation", L"guard-restart",
                L"all-dead-runtime", L"all-dead-saved", L"all-dead-retained", L"all-dead-corrupt",
                L"guardian-retire-retry"}) {
            std::printf("\npersistent mode %ls\n", name); scenario(name, ++index);
        }
        std::printf("persistent display mode process scenarios: %u/%u PASS\n", index, index);
        return failures ? 1 : 0;
    } catch (const std::exception& error) { std::printf("FAIL %s\n", error.what()); return 1; }
}
