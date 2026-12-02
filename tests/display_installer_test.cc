#include "win/display_installer.h"
#include "win/display_growth.h"
#include "win/display_driver_store.h"
#include "win/display_driver_lifecycle_store.h"
#include "win/display_driver_compensation_session.h"
#include "win/display_driver_recovery_reservation.h"
#include "win/display_driver_adapter_restore.h"
#include "win/display_driver_compensation_execute.h"
#include "win/display_driver_layout_restore.h"
#include "win/display_topology_store.h"
#include "chast/machine_state_security.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <chrono>
#include <thread>
#include <wtsapi32.h>
#include <setupapi.h>
#include <devguid.h>
#include <devpkey.h>

namespace {
void require(bool ok, const char* text) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", text);
    if (!ok) throw std::runtime_error(text);
}
struct Handle { HANDLE value = nullptr; ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); } };
struct State {
    chast::DisplayGrowthJournal growth; // Section prefix also mapped by the real helper.
    volatile LONG ready = 0, guardian = 0, installer = 0, descendant = 0, writes = 0;
    volatile LONG release = 0, checkpoint = 0, result = -1;
    volatile LONG commands = 0, confirmed = 0;
    volatile LONG effect_stage = 0, effect_checks = 0, effect_observed = 0;
    volatile LONG ownership_commits = 0;
    volatile LONG compensation_case = 0, runtime_mask = 0;
    volatile LONG desktop_case = 0, desktop_effect = 0;
    DWORD code = 99;
};
State* state = nullptr;
bool owner_process = false;
bool execution_test_mode = false;
uint32_t execution_target_index = 0;
bool deny_store_directory = false, deny_store_file = false, deny_store_hardening = false;
bool fail_store_flush = false, short_store_write = false;
struct FinalizationFault {
    std::string kind;
    unsigned renames = 0;
    unsigned fail_rename = 0, after_rename = 0, crash_rename = 0;
    bool crash_receipt = false;
} finalization_fault;
bool deny_compensation_administrator = false;
bool fail_published_identity = false, fail_next_final_path = false;
chast::DisplayUninstallDesktopContext compensation_live_context;
std::function<bool(chast::DisplayUninstallDesktopContext&, std::string*)> compensation_context_reader;
std::wstring store_root() {
    wchar_t root[32768]{};
    const auto size = GetEnvironmentVariableW(L"CHAST_DRIVER_STORE_ROOT", root, 32768);
    return size && size < 32768 ? std::wstring(root, size) : std::wstring();
}
std::wstring topology_store_path() {
    wchar_t path[32768]{};
    const auto size = GetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_TOPOLOGY_STORE", path,
                                               static_cast<DWORD>(std::size(path)));
    return size && size < std::size(path) ? std::wstring(path, size) : std::wstring();
}
bool store_directory_trusted(const std::wstring& path, std::string*) {
    auto normalized = path.starts_with(L"\\\\?\\") ? path.substr(4) : path;
    return !deny_store_directory && !store_root().empty() && normalized == store_root() + L"\\chast";
}
bool store_file_trusted(void* file, std::string*) {
    wchar_t path[32768]{};
    const auto size = GetFinalPathNameByHandleW(file, path, 32768, FILE_NAME_NORMALIZED);
    return !deny_store_file && size && size < 32768 &&
        store_directory_trusted(std::filesystem::path(path).parent_path().wstring(), nullptr);
}
bool store_harden(void* file, const std::wstring& path, std::string*) {
    const bool gate_file = path.ends_with(L"display-driver.transaction-gate");
    return (gate_file || !deny_store_hardening) && store_file_trusted(file, nullptr);
}
bool store_path_trusted(const std::wstring& path, std::string*) {
    return !deny_store_file && store_directory_trusted(std::filesystem::path(path).parent_path().wstring(), nullptr);
}
BOOL WINAPI store_flush(HANDLE file) {
    wchar_t path[32768]{};
    const auto size = GetFinalPathNameByHandleW(file, path, 32768, FILE_NAME_NORMALIZED);
    const bool receipt = size && size < 32768 && std::wstring(path, size).ends_with(L".finalization");
    if (fail_store_flush || (receipt && finalization_fault.kind == "receipt-flush")) return FALSE;
    const BOOL result = FlushFileBuffers(file);
    if (receipt && finalization_fault.crash_receipt && result && state) {
        InterlockedExchange(&state->checkpoint, 10); Sleep(INFINITE);
    }
    return result;
}
BOOL WINAPI store_rename(HANDLE file, FILE_INFO_BY_HANDLE_CLASS kind, LPVOID data, DWORD bytes) {
    if (kind != FileRenameInfo || !data) return SetFileInformationByHandle(file, kind, data, bytes);
    const auto* rename = static_cast<FILE_RENAME_INFO*>(data);
    const std::wstring destination(rename->FileName, rename->FileNameLength / sizeof(wchar_t));
    if (destination.find(L".rollback-") == std::wstring::npos) {
        const BOOL renamed = SetFileInformationByHandle(file, kind, data, bytes);
        if (renamed && fail_published_identity) {
            fail_published_identity = false;
            fail_next_final_path = true;
        }
        return renamed;
    }
    require(!store_root().empty() && destination.starts_with(store_root()) && !rename->ReplaceIfExists,
        "joint archival never replaces a file or leaves its unique fixture directory");
    const auto step = ++finalization_fault.renames;
    if (step == finalization_fault.fail_rename) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    const BOOL renamed = SetFileInformationByHandle(file, kind, data, bytes);
    if (renamed && step == finalization_fault.crash_rename && state) {
        InterlockedExchange(&state->checkpoint, static_cast<LONG>(step)); Sleep(INFINITE);
    }
    if (renamed && step == finalization_fault.after_rename) { SetLastError(ERROR_GEN_FAILURE); return FALSE; }
    return renamed;
}
DWORD WINAPI store_final_path(HANDLE file, LPWSTR path, DWORD size, DWORD flags) {
    if (fail_next_final_path) {
        fail_next_final_path = false;
        SetLastError(ERROR_GEN_FAILURE);
        return 0;
    }
    return GetFinalPathNameByHandleW(file, path, size, flags);
}
bool store_administrator() { return !deny_compensation_administrator && !store_root().empty(); }
bool store_context(chast::DisplayUninstallDesktopContext& context, std::string* error) {
    if (store_root().empty()) return false;
    if (compensation_context_reader) return compensation_context_reader(context, error);
    context = compensation_live_context;
    if (execution_test_mode && state && state->compensation_case == 33 && state->writes) ++context.boot_id;
    return true;
}
struct DesktopBoundary {
    bool active = false;
    std::string scenario;
    WTSINFOEXW info{};
    unsigned wts_freed = 0, desktop_opened = 0, desktop_closed = 0;
} desktop_boundary;
BOOL WINAPI desktop_process_session(DWORD pid, DWORD* session) {
    if (!desktop_boundary.active) return ProcessIdToSessionId(pid, session);
    *session = desktop_boundary.scenario == "wrong-session" ? 3 : 2;
    return desktop_boundary.scenario != "session-unreadable";
}
BOOL WINAPI desktop_wts_query(HANDLE server, DWORD session, WTS_INFO_CLASS kind, LPWSTR* storage, DWORD* bytes) {
    if (!desktop_boundary.active) return WTSQuerySessionInformationW(server, session, kind, storage, bytes);
    auto& test = desktop_boundary;
    require(kind == WTSSessionInfoEx && session == 2, "desktop readiness queries only the original session information");
    *storage = nullptr; *bytes = 0;
    if (test.scenario == "wts-failed") return FALSE;
    test.info = {}; test.info.Level = test.scenario == "wts-level" ? 2 : 1;
    auto& data = test.info.Data.WTSInfoExLevel1;
    data.SessionId = test.scenario == "wts-session" ? 3 : 2;
    data.SessionState = test.scenario == "disconnected" ? WTSDisconnected : WTSActive;
    data.SessionFlags = test.scenario == "locked" ? WTS_SESSIONSTATE_LOCK :
        test.scenario == "unknown-lock" ? WTS_SESSIONSTATE_UNKNOWN : WTS_SESSIONSTATE_UNLOCK;
    *storage = reinterpret_cast<LPWSTR>(&test.info);
    *bytes = test.scenario == "wts-truncated" ? sizeof(test.info) - 1 : sizeof(test.info);
    return TRUE;
}
void WINAPI desktop_wts_free(PVOID storage) {
    if (!desktop_boundary.active) { WTSFreeMemory(storage); return; }
    require(storage == &desktop_boundary.info, "release exactly the query-owned session evidence");
    ++desktop_boundary.wts_freed;
}
HWINSTA WINAPI desktop_station() {
    return desktop_boundary.active ? reinterpret_cast<HWINSTA>(uintptr_t(1)) : GetProcessWindowStation();
}
HDESK WINAPI desktop_thread(DWORD id) {
    return desktop_boundary.active ? reinterpret_cast<HDESK>(uintptr_t(2)) : GetThreadDesktop(id);
}
HDESK WINAPI desktop_input(DWORD flags, BOOL inherit, ACCESS_MASK access) {
    if (!desktop_boundary.active) return OpenInputDesktop(flags, inherit, access);
    require(!flags && !inherit && access == DESKTOP_READOBJECTS, "readiness requests only input-desktop read access");
    if (desktop_boundary.scenario == "input-unavailable") return nullptr;
    ++desktop_boundary.desktop_opened;
    return reinterpret_cast<HDESK>(uintptr_t(3));
}
BOOL WINAPI desktop_close(HDESK handle) {
    if (!desktop_boundary.active) return CloseDesktop(handle);
    require(handle == reinterpret_cast<HDESK>(uintptr_t(3)), "readiness closes only its opened input desktop");
    ++desktop_boundary.desktop_closed; return TRUE;
}
BOOL WINAPI desktop_object_info(HANDLE handle, int kind, PVOID storage, DWORD bytes, DWORD* needed) {
    if (!desktop_boundary.active) return GetUserObjectInformationW(handle, kind, storage, bytes, needed);
    const auto& scenario = desktop_boundary.scenario;
    require(kind == UOI_NAME, "readiness queries only desktop or station identity");
    if (scenario == "name-failed") return FALSE;
    const auto id = reinterpret_cast<uintptr_t>(handle);
    std::wstring name = id == 1 ? L"WinSta0" : L"Default";
    if (scenario == "wrong-station" && id == 1) name = L"Service-0";
    if (scenario == "wrong-thread" && id == 2) name = L"Other";
    if (scenario == "secure-input" && id == 3) name = L"Winlogon";
    name.push_back(0);
    if (scenario == "name-tail") { name += L"unexpected"; name.push_back(0); }
    *needed = static_cast<DWORD>(name.size() * sizeof(wchar_t));
    require(*needed <= bytes, "mock desktop name fits the production query buffer");
    std::memcpy(storage, name.data(), *needed);
    if (scenario == "name-unbounded") *needed = bytes + 2;
    if (scenario == "name-unterminated") static_cast<wchar_t*>(storage)[name.size() - 1] = L'x';
    return TRUE;
}
BOOL WINAPI store_write(HANDLE file, LPCVOID bytes, DWORD size, LPDWORD written, LPOVERLAPPED overlapped) {
    UINT magic = 0; if (size >= sizeof(magic)) std::memcpy(&magic, bytes, sizeof(magic));
    const bool short_receipt = magic == 0x43434631 && finalization_fault.kind == "receipt-short";
    return WriteFile(file, bytes, (short_store_write || short_receipt) && size ? size - 1 : size, written, overlapped);
}
chast::VirtualDisplayProbe driver_probe(chast::DisplayDriverAction action, bool completed) {
    chast::VirtualDisplayProbe p; p.platform_supported = true;
    const bool present = action == chast::DisplayDriverAction::Install ? completed :
        action == chast::DisplayDriverAction::Remove ? !completed : true;
    if (present) {
        p.adapter_present = p.service_registered = true;
        p.adapter_instances = {L"root\\usbmmidd\\test"};
    }
    if (action == chast::DisplayDriverAction::Stop && !completed) {
        p.monitor_instances = {L"monitor\\old"}; p.active_monitors = 1;
    }
    return p;
}
bool effect_ready(chast::DisplayDriverEffectJournal& journal, std::string* error) {
    InterlockedIncrement(&state->effect_checks);
    if (state->checkpoint == 2) {
        while (state->effect_stage != 1) Sleep(10);
        return true; // Exit-zero helper without a published completion.
    }
    const bool result = chast::display_driver_effect_ready(journal, error, [&] {
        auto p = driver_probe(journal.action, state->effect_stage == 1);
        if (state->effect_stage == 2) p.scan_error = "injected incomplete scan";
        if (state->effect_stage == 3) { p.adapter_present = p.service_registered = true;
            p.adapter_instances = {L"root\\usbmmidd\\external", L"root\\usbmmidd\\test"}; }
        return p;
    }, [&](const auto&, std::string*) { return state->effect_stage == 1; });
    if (result) InterlockedExchange(&state->effect_observed, journal.outcome);
    return result;
}
BOOL WINAPI create_process(LPCWSTR app, LPWSTR command, LPSECURITY_ATTRIBUTES process_security,
    LPSECURITY_ATTRIBUTES thread_security, BOOL inherit, DWORD flags, LPVOID environment,
    LPCWSTR directory, LPSTARTUPINFOW startup, LPPROCESS_INFORMATION process) {
    if (state && owner_process && std::wstring(command).find(L" \"--fake\" ") != std::wstring::npos && state->checkpoint == 1) {
        InterlockedExchange(&state->ready, 1); Sleep(INFINITE);
    }
    return CreateProcessW(app, command, process_security, thread_security, inherit, flags, environment, directory, startup, process);
}
}
bool test_commit_virtual_display_install_transaction(bool previous_present,
    const std::string& previous_json, const std::string& resulting_json, std::string* error) {
    chast::VirtualDisplayInstallRecord resulting;
    chast::VirtualDisplayInstallRecord previous;
    std::string detail;
    const bool valid = previous_present &&
        chast::parse_virtual_display_install_json(previous_json, &previous, &detail) &&
        chast::parse_virtual_display_install_json(resulting_json, &resulting, &detail) &&
        !resulting.transaction_id.empty() && resulting.owned;
    if (!valid) {
        if (error) *error = "test ownership metadata was not preserved";
        return false;
    }
    InterlockedIncrement(&state->ownership_commits);
    if (error) error->clear();
    return true;
}
// All filesystem operations are real; only ACL checks/hardening are replaced
// within this source include, scoped to this test's unique temporary directory.
#define machine_state_directory_trusted ::store_directory_trusted
#define machine_state_file_handle_trusted ::store_file_trusted
#define harden_machine_state_file_handle ::store_harden
#define machine_state_file_trusted ::store_path_trusted
#define FlushFileBuffers ::store_flush
#define WriteFile ::store_write
#define commit_virtual_display_install_transaction ::test_commit_virtual_display_install_transaction
#include "../src/win/display_driver_store.cc"
#define ProcessIdToSessionId ::desktop_process_session
#define WTSQuerySessionInformationW ::desktop_wts_query
#define WTSFreeMemory ::desktop_wts_free
#define GetProcessWindowStation ::desktop_station
#define GetThreadDesktop ::desktop_thread
#define OpenInputDesktop ::desktop_input
#define CloseDesktop ::desktop_close
#define GetUserObjectInformationW ::desktop_object_info
#include "../src/win/display_uninstall_topology.cc"
#undef ProcessIdToSessionId
#undef WTSQuerySessionInformationW
#undef WTSFreeMemory
#undef GetProcessWindowStation
#undef GetThreadDesktop
#undef OpenInputDesktop
#undef CloseDesktop
#undef GetUserObjectInformationW
#define process_is_elevated_administrator ::store_administrator
#define read_display_uninstall_context ::store_context
#include "../src/win/display_recovery_identity.cc"
#define SetFileInformationByHandle ::store_rename
#define GetFinalPathNameByHandleW ::store_final_path
#define fail machine_state_file_store_fail
#define path_of machine_state_file_store_path_of
#include "../src/win/machine_state_file_store.cc"
#undef path_of
#undef fail
#include "../src/win/display_driver_lifecycle_store.cc"
#define fail display_recovery_coordinator_store_fail
#include "../src/win/display_recovery_coordinator_store.cc"
#undef fail
#define fail display_recovery_coordinator_approval_fail
#include "../src/win/display_recovery_coordinator_approval.cc"
#undef fail
#undef GetFinalPathNameByHandleW
#undef SetFileInformationByHandle
#undef read_display_uninstall_context
#undef process_is_elevated_administrator
#undef machine_state_directory_trusted
#undef machine_state_file_handle_trusted
#undef harden_machine_state_file_handle
#undef machine_state_file_trusted
#undef FlushFileBuffers
#undef WriteFile
#undef commit_virtual_display_install_transaction
namespace {
struct SessionPackageGuard {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~SessionPackageGuard() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    bool active() const { return handle != INVALID_HANDLE_VALUE; }
    std::vector<uintptr_t> native_handles() const {
        return active() ? std::vector<uintptr_t>{reinterpret_cast<uintptr_t>(handle)} : std::vector<uintptr_t>{};
    }
};
struct SessionReaders {
    chast::DisplayDriverCompensationObservation observed;
    std::string failure;
    unsigned inventories = 0, runtimes = 0, owners = 0, topologies = 0, desktops = 0, pending = 0, packages = 0;
    bool package_locked = false;
} session_readers;
std::string custody_failure;
unsigned custody_launch_attempts = 0;
BOOL WINAPI custody_create_process(LPCWSTR app, LPWSTR command, LPSECURITY_ATTRIBUTES process_security,
    LPSECURITY_ATTRIBUTES thread_security, BOOL inherit, DWORD flags, LPVOID environment,
    LPCWSTR directory, LPSTARTUPINFOW startup, LPPROCESS_INFORMATION child) {
    ++custody_launch_attempts;
    if (custody_failure == "create-failed") { SetLastError(ERROR_FILE_NOT_FOUND); return FALSE; }
    wchar_t path[32768]{}; GetModuleFileNameW(nullptr, path, 32768);
    const std::wstring original = command;
    const auto end = original.find(L'"', 1);
    require(end != std::wstring::npos, "custody helper launch quotes its fixed executable");
    std::wstring redirected = L"\"" + std::wstring(path) + L"\"" + original.substr(end + 1);
    if (custody_failure == "wrong-version") redirected.replace(redirected.find(L"--compensation-custody"),
        std::wstring(L"--compensation-custody").size(), L"--custody-invalid-version");
    (void)app;
    return CreateProcessW(path, redirected.data(), process_security, thread_security, inherit, flags,
        environment, directory, startup, child);
}
BOOL WINAPI custody_terminate_job(HANDLE job, UINT code) {
    if (state && (custody_failure == "helper-crash" || custody_failure == "helper-crash-drop")) {
        InterlockedExchange(&state->effect_checks, 1);
        while (state->effect_stage == 6) Sleep(10);
    }
    return TerminateJobObject(job, code);
}
std::wstring session_package_dir() { return store_root() + L"\\chast"; }
std::wstring session_package_path() { return session_package_dir() + L"\\compensation-package"; }
bool session_package_locked() {
    Handle competing;
    competing.value = CreateFileW(session_package_path().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    return competing.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION;
}
chast::VirtualDisplayPackageStatus session_verify_package(const std::wstring& directory, std::string*, std::string*,
    std::string* digest, SessionPackageGuard* guard) {
    ++session_readers.packages;
    require(directory == session_package_dir(), "preparation uses only the fixed fixture package directory");
    if (session_readers.failure == "package-failure") return chast::VirtualDisplayPackageStatus::Missing;
    *digest = session_readers.failure == "package-change" ? std::string(64, 'c') : session_readers.observed.verified_package_sha256;
    if (session_readers.failure != "package-unlocked")
        guard->handle = CreateFileW(session_package_path().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    return chast::VirtualDisplayPackageStatus::Ok;
}
void session_check_package() {
    require(session_package_locked(), "every compensation device observation retains the real fixture package file lock");
    session_readers.package_locked = true;
}
chast::VirtualDisplayProbe session_probe() {
    session_check_package(); ++session_readers.inventories;
    auto value = session_readers.observed.inventory;
    if (session_readers.failure == "scan-failure" || (session_readers.failure == "scan-change" && session_readers.inventories % 2 == 0))
        value.scan_error = "injected incomplete scan";
    if (session_readers.failure == "partial") value.adapter_instances.pop_back();
    return value;
}
bool session_runtime(const std::vector<std::wstring>& ids, std::vector<chast::VirtualDisplayAdapterRuntime>& value, std::string*) {
    session_check_package(); ++session_readers.runtimes;
    require(ids == session_readers.observed.inventory.adapter_instances, "prepared compensation queries only exact current original adapters");
    value = session_readers.observed.runtime;
    if (execution_test_mode && state) {
        for (size_t i = 0; i < value.size(); ++i) value[i].status = (state->runtime_mask & (LONG(1) << i)) ? DN_STARTED : 0;
        if (state->compensation_case == 24 && state->writes) value[1].status = DN_STARTED;
    }
    if (session_readers.failure == "runtime-change" && session_readers.runtimes % 2 == 0) value[0].status ^= DN_STARTED;
    if (session_readers.failure == "runtime-incomplete") value.pop_back();
    return session_readers.failure != "runtime-failure";
}
bool session_owner(chast::VirtualDisplayInstallRecord* value) {
    session_check_package(); ++session_readers.owners; *value = session_readers.observed.ownership;
    if (session_readers.failure == "owner-change" && session_readers.owners % 2 == 0) value->transaction_id[0] = 'f';
    if (session_readers.failure == "owner-replaced") value->transaction_id[0] = 'f';
    if (execution_test_mode && state && state->compensation_case == 31 && state->writes) value->transaction_id = std::string(32, 'f');
    return session_readers.failure != "owner-failure";
}
bool session_topology(std::vector<uint8_t>& value, std::string* error) {
    session_check_package(); ++session_readers.topologies; value = session_readers.observed.topology;
    if (execution_test_mode && state && state->desktop_case && state->desktop_effect) {
        Handle source;
        source.value = CreateFileW(chast::display_driver_lifecycle_pending_path().c_str(), GENERIC_READ | READ_CONTROL,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        chast::DisplayDriverLifecycleState original;
        require(chast::load_display_driver_lifecycle_store(source.value, original, error), "read original fixture desktop through a separate file position");
        value = original.restore_baseline.topology;
        if (state->desktop_case == 122) {
            chast::DisplayUninstallTopology changed;
            require(chast::decode_display_uninstall_topology(value, changed, error), "decode external layout fixture");
            ++changed.layout.modes[0].sourceMode.position.x;
            require(chast::encode_display_uninstall_topology(changed, value, error), "move only a simulated physical output after the request");
        }
    }
    if (session_readers.failure == "topology-change" && session_readers.topologies % 2 == 0) {
        chast::DisplayUninstallTopology changed;
        require(chast::decode_display_uninstall_topology(value, changed, error), "decode compensation fixture desktop");
        ++changed.layout.modes[0].sourceMode.position.x;
        require(chast::encode_display_uninstall_topology(changed, value, error), "move only the simulated fixture display");
    }
    return session_readers.failure != "topology-failure";
}
bool session_desktop_ready(const chast::DisplayUninstallDesktopContext& context, std::string* error) {
    ++session_readers.desktops;
    const bool ready = context == compensation_live_context && session_readers.failure != "desktop-locked" &&
        !(session_readers.failure == "desktop-late" && session_readers.desktops >= 3);
    if (!ready && error) *error = "injected noninteractive or unavailable desktop";
    return ready;
}
bool session_recovery_pending(std::string* error) {
    ++session_readers.pending;
    const bool pending = session_readers.failure == "pending-desktop" ||
        (session_readers.failure == "pending-desktop-late" && session_readers.pending >= 3);
    if (session_readers.failure == "pending-unreadable" && error) *error = "injected unreadable desktop recovery";
    return pending;
}
}
#define process_is_elevated_administrator ::store_administrator
#define read_display_uninstall_context ::store_context
#define display_uninstall_desktop_ready ::session_desktop_ready
#define VirtualDisplayPackageGuard ::SessionPackageGuard
#define default_virtual_display_package_dir ::session_package_dir
#define verify_virtual_display_package ::session_verify_package
#define probe_virtual_display ::session_probe
#define read_virtual_display_adapter_runtime ::session_runtime
#define read_install_record ::session_owner
#define capture_display_uninstall_topology ::session_topology
#define display_recovery_store_pending ::session_recovery_pending
#include "../src/win/display_driver_compensation_session.cc"
#undef process_is_elevated_administrator
#undef read_display_uninstall_context
#undef display_uninstall_desktop_ready
#undef VirtualDisplayPackageGuard
#undef default_virtual_display_package_dir
#undef verify_virtual_display_package
#undef probe_virtual_display
#undef read_virtual_display_adapter_runtime
#undef read_install_record
#undef capture_display_uninstall_topology
#undef display_recovery_store_pending
#define process_is_elevated_administrator ::store_administrator
#include "../src/win/display_driver_recovery_reservation.cc"
#undef process_is_elevated_administrator
#define process_is_elevated_administrator ::store_administrator
#define read_display_uninstall_context ::store_context
#define display_uninstall_desktop_ready ::session_desktop_ready
#define CreateProcessW ::custody_create_process
#define TerminateJobObject ::custody_terminate_job
#include "../src/win/display_driver_compensation_guard.cc"
#undef TerminateJobObject
#undef CreateProcessW
#undef process_is_elevated_administrator
#undef read_display_uninstall_context
#undef display_uninstall_desktop_ready
// Exercise the production launcher; only a checkpoint before the fake program
// is intercepted. No test ever invokes a driver installer or display API.
#define CreateProcessW ::create_process
#define display_driver_effect_ready ::effect_ready
#include "../src/win/display_installer.cc"
#undef CreateProcessW
#undef display_driver_effect_ready
#include "host/virtual_display_driver.h"

namespace {
struct AdapterBoundary {
    std::string fault;
    std::wstring instance;
    unsigned created = 0, opened = 0, closed = 0, runtime = 0, params = 0, submitted = 0, revalidated = 0;
    bool quiet = false, staged = false;
} adapter_boundary;
HDEVINFO WINAPI adapter_create(const GUID* guid, HWND window) {
    require(guid && *guid == GUID_DEVCLASS_DISPLAY && !window, "restore opens only a local display-class information set");
    if (adapter_boundary.fault == "create") { SetLastError(ERROR_ACCESS_DENIED); return INVALID_HANDLE_VALUE; }
    ++adapter_boundary.created; return reinterpret_cast<HDEVINFO>(uintptr_t(42));
}
BOOL WINAPI adapter_destroy(HDEVINFO set) {
    require(set == reinterpret_cast<HDEVINFO>(uintptr_t(42)), "close only the fixture-owned display device information set");
    ++adapter_boundary.closed; return TRUE;
}
BOOL WINAPI adapter_open(HDEVINFO set, PCWSTR id, HWND window, DWORD flags, SP_DEVINFO_DATA* device) {
    require(set == reinterpret_cast<HDEVINFO>(uintptr_t(42)) && id == adapter_boundary.instance && !window && !flags &&
        device->cbSize == sizeof(*device), "restore opens exactly the recorded PnP instance without enumeration or wildcards");
    ++adapter_boundary.opened;
    if (adapter_boundary.fault == "open") { SetLastError(ERROR_NO_SUCH_DEVINST); return FALSE; }
    device->DevInst = 42; device->ClassGuid = adapter_boundary.fault == "class" ? GUID_DEVCLASS_MONITOR : GUID_DEVCLASS_DISPLAY;
    return TRUE;
}
BOOL WINAPI adapter_instance(HDEVINFO, SP_DEVINFO_DATA*, PWSTR buffer, DWORD capacity, DWORD* used) {
    const auto& fault = adapter_boundary.fault;
    if (fault == "instance-read") return FALSE;
    auto id = fault == "instance-changed" ? L"root\\usbmmidd\\foreign" : adapter_boundary.instance;
    *used = static_cast<DWORD>(id.size() + 1);
    require(capacity >= *used, "exact adapter identity fits the bounded query");
    std::copy(id.c_str(), id.c_str() + *used, buffer);
    if (fault == "instance-tail") { buffer[*used] = 0; ++*used; }
    if (fault == "instance-unterminated") buffer[*used - 1] = L'x';
    return TRUE;
}
CONFIGRET WINAPI adapter_id(DEVINST node, PWSTR buffer, ULONG capacity, ULONG flags) {
    require(node == 42 && !flags && capacity > adapter_boundary.instance.size(), "read only the opened adapter devnode identity");
    if (adapter_boundary.fault == "devnode-missing") return CR_NO_SUCH_DEVNODE;
    if (adapter_boundary.fault == "devnode-unterminated") { std::fill(buffer, buffer + capacity, L'x'); return CR_SUCCESS; }
    const auto id = adapter_boundary.fault == "devnode-changed" ? L"root\\usbmmidd\\foreign" : adapter_boundary.instance;
    std::copy(id.c_str(), id.c_str() + id.size() + 1, buffer); return CR_SUCCESS;
}
CONFIGRET WINAPI adapter_locate(PDEVINST node, DEVINSTID_W id, ULONG flags) {
    require(id == adapter_boundary.instance && flags == CM_LOCATE_DEVNODE_NORMAL, "reject phantom nodes and locate only the exact original adapter");
    if (adapter_boundary.fault == "locate") return CR_NO_SUCH_DEVNODE;
    *node = adapter_boundary.fault == "replaced" ? 43 : 42; return CR_SUCCESS;
}
BOOL WINAPI adapter_property(HDEVINFO, SP_DEVINFO_DATA* device, const DEVPROPKEY* key, DEVPROPTYPE* type,
    PBYTE buffer, DWORD capacity, DWORD* used, DWORD flags) {
    require(device->DevInst == 42 && !flags && buffer, "query only bound adapter identity properties into a bounded buffer");
    const bool hardware = *key == DEVPKEY_Device_HardwareIds;
    require(hardware || *key == DEVPKEY_Device_Service, "restore requires hardware and service identity, never friendly-name matching");
    const auto& fault = adapter_boundary.fault;
    if (fault == "property-read") return FALSE;
    std::wstring text = hardware ? (fault == "hardware" ? L"root\\other_usbmmidd" : fault == "root-hardware" ? L"ROOT\\USBMMIDD" : L"usbmmIdd") :
        (fault == "service" ? L"other_usbmmidd" : fault == "umdf-service" ? L"usbmmIdd" : L"WUDFRd");
    text.push_back(0); if (hardware) text.push_back(0);
    if (fault == "property-embedded") text[1] = 0;
    if (fault == "property-unterminated") text.back() = L'x';
    *type = fault == "property-type" ? DEVPROP_TYPE_UINT32 : hardware ? DEVPROP_TYPE_STRING_LIST : DEVPROP_TYPE_STRING;
    *used = static_cast<DWORD>(text.size() * sizeof(wchar_t));
    require(*used <= capacity, "fixture property fits the production bound");
    std::memcpy(buffer, text.data(), *used);
    if (fault == "property-oversized") *used = capacity + 2;
    if (fault == "property-odd") --*used;
    return TRUE;
}
CONFIGRET WINAPI adapter_status(PULONG status, PULONG problem, DEVINST node, ULONG flags) {
    require(node == 42 && !flags, "restore inspects the exact adapter immediately before submitting its change");
    ++adapter_boundary.runtime;
    const auto& fault = adapter_boundary.fault;
    if (fault == "runtime-read") return CR_FAILURE;
    *status = fault == "running" || (fault == "late-running" && adapter_boundary.runtime == 2) ? DN_STARTED :
        fault == "problem" ? DN_HAS_PROBLEM : fault == "runtime-restart" ? DN_NEED_RESTART : 0;
    *problem = fault == "problem" ? 22 : 0; return CR_SUCCESS;
}
BOOL WINAPI adapter_get_params(HDEVINFO, SP_DEVINFO_DATA* device, SP_DEVINSTALL_PARAMS_W* params) {
    require(device->DevInst == 42 && params->cbSize == sizeof(*params), "read installer result flags for only the exact adapter");
    ++adapter_boundary.params;
    const auto& fault = adapter_boundary.fault;
    if (fault == "get-params" || ((fault == "result-unknown" || fault == "submit-result-unknown") && adapter_boundary.params == 2)) {
        SetLastError(ERROR_ACCESS_DENIED); return FALSE;
    }
    params->Flags = fault == "existing-reboot" ? DI_NEEDREBOOT : fault == "existing-restart" ? DI_NEEDRESTART :
        fault == "do-not-configure" ? DI_DONOTCALLCONFIGMG :
        adapter_boundary.params == 2 && (fault == "reboot" || fault == "submit-reboot") ? DI_NEEDREBOOT :
        adapter_boundary.params == 2 && fault == "restart" ? DI_NEEDRESTART : 0;
    return TRUE;
}
BOOL WINAPI adapter_set_params(HDEVINFO, SP_DEVINFO_DATA* device, SP_DEVINSTALL_PARAMS_W* params) {
    require(device->DevInst == 42 && (params->Flags & DI_QUIETINSTALL), "restoration forbids interactive installer UI");
    if (adapter_boundary.fault == "set-params") { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    adapter_boundary.quiet = true; return TRUE;
}
BOOL WINAPI adapter_set_change(HDEVINFO, SP_DEVINFO_DATA* device, SP_CLASSINSTALL_HEADER* header, DWORD bytes) {
    const auto* change = reinterpret_cast<SP_PROPCHANGE_PARAMS*>(header);
    require(device->DevInst == 42 && bytes == sizeof(*change) && header->cbSize == sizeof(*header) &&
        header->InstallFunction == DIF_PROPERTYCHANGE && change->StateChange == DICS_PROPCHANGE &&
        change->Scope == DICS_FLAG_CONFIGSPECIFIC && !change->HwProfile,
        "restore stages only an exact current-profile property change without global enable");
    if (adapter_boundary.fault == "set-change") { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    adapter_boundary.staged = true; return TRUE;
}
BOOL WINAPI adapter_submit(DI_FUNCTION operation, HDEVINFO, SP_DEVINFO_DATA* device) {
    require(operation == DIF_PROPERTYCHANGE && device->DevInst == 42 && adapter_boundary.quiet && adapter_boundary.staged &&
        (execution_test_mode ? session_readers.inventories >= 4 : adapter_boundary.revalidated == 2) && adapter_boundary.runtime == 2,
        "request submission follows both complete observations and exact devnode rechecks");
    ++adapter_boundary.submitted;
    if (execution_test_mode && state) {
        InterlockedIncrement(&state->commands);
        if (state->compensation_case == 5) {
            wchar_t path[32768]{}; GetModuleFileNameW(nullptr, path, 32768);
            std::wstring command = L"\"" + std::wstring(path) + L"\" --compensation-action-descendant";
            STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
            require(CreateProcessW(path, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child),
                "create only a test descendant that automatically inherits the compensation job");
            InterlockedExchange(&state->descendant, child.dwProcessId); CloseHandle(child.hThread); CloseHandle(child.hProcess);
        } else {
            InterlockedExchange(&state->checkpoint, 2);
            const auto deadline = GetTickCount64() + 10000;
            while (!state->release && GetTickCount64() < deadline) Sleep(10);
            require(state->release != 0, "runner releases only the simulated adapter API call");
            if (state->compensation_case != 12 && state->compensation_case != 13)
                InterlockedOr(&state->runtime_mask, LONG(1) << execution_target_index);
            InterlockedIncrement(&state->writes);
            if (state->compensation_case == 17) ExitProcess(77); // Isolated worker dies after its simulated effect.
        }
    }
    if (adapter_boundary.fault == "submit" || adapter_boundary.fault == "submit-reboot" || adapter_boundary.fault == "submit-result-unknown") {
        SetLastError(ERROR_GEN_FAILURE); return FALSE;
    }
    return TRUE;
}
} // namespace
#define process_is_elevated_administrator ::store_administrator
#define read_display_uninstall_context ::store_context
#define display_uninstall_desktop_ready ::session_desktop_ready
#define SetupDiCreateDeviceInfoList ::adapter_create
#define SetupDiDestroyDeviceInfoList ::adapter_destroy
#define SetupDiOpenDeviceInfoW ::adapter_open
#define SetupDiGetDeviceInstanceIdW ::adapter_instance
#define SetupDiGetDevicePropertyW ::adapter_property
#define CM_Get_Device_IDW ::adapter_id
#define CM_Locate_DevNodeW ::adapter_locate
#define CM_Get_DevNode_Status ::adapter_status
#define SetupDiGetDeviceInstallParamsW ::adapter_get_params
#define SetupDiSetDeviceInstallParamsW ::adapter_set_params
#define SetupDiSetClassInstallParamsW ::adapter_set_change
#define SetupDiCallClassInstaller ::adapter_submit
#include "../src/win/display_driver_adapter_restore.cc"
#undef process_is_elevated_administrator
#undef read_display_uninstall_context
#undef display_uninstall_desktop_ready
#undef SetupDiCreateDeviceInfoList
#undef SetupDiDestroyDeviceInfoList
#undef SetupDiOpenDeviceInfoW
#undef SetupDiGetDeviceInstanceIdW
#undef SetupDiGetDevicePropertyW
#undef CM_Get_Device_IDW
#undef CM_Locate_DevNodeW
#undef CM_Get_DevNode_Status
#undef SetupDiGetDeviceInstallParamsW
#undef SetupDiSetDeviceInstallParamsW
#undef SetupDiSetClassInstallParamsW
#undef SetupDiCallClassInstaller

namespace {
BOOL WINAPI execution_create_process(LPCWSTR, LPWSTR command, LPSECURITY_ATTRIBUTES process_security,
    LPSECURITY_ATTRIBUTES thread_security, BOOL inherit, DWORD flags, LPVOID environment,
    LPCWSTR directory, LPSTARTUPINFOW startup, LPPROCESS_INFORMATION process) {
    require(execution_test_mode && state && !store_root().empty(), "execution launcher remains scoped to an isolated fixture");
    if (state->compensation_case == 8 || state->desktop_case == 108) { SetLastError(ERROR_FILE_NOT_FOUND); return FALSE; }
    if (state->compensation_case == 21 || state->compensation_case == 22) {
        InterlockedExchange(&state->checkpoint, 1);
        const auto deadline = GetTickCount64() + 10000;
        while (!state->effect_stage && GetTickCount64() < deadline) Sleep(10);
        require(state->effect_stage != 0, "test runner controls the suspended-worker-before-intent boundary");
    }
    wchar_t path[32768]{}; GetModuleFileNameW(nullptr, path, 32768);
    const std::wstring original = command;
    const auto quote = original.find(L'"', 1);
    require(quote != std::wstring::npos &&
        (original.find(L"--compensation-adapter-worker") != std::wstring::npos || original.find(L"--compensation-desktop-worker") != std::wstring::npos),
        "execution launches only a fixed compensation worker protocol");
    auto redirected = L"\"" + std::wstring(path) + L"\"" + original.substr(quote + 1);
    const BOOL started = CreateProcessW(path, redirected.data(), process_security, thread_security, inherit, flags,
        environment, directory, startup, process);
    if (started) InterlockedExchange(&state->installer, process->dwProcessId);
    return started;
}
DWORD WINAPI execution_resume_thread(HANDLE thread) {
    if (execution_test_mode && state && state->compensation_case == 38 &&
        InterlockedIncrement(&state->effect_stage) == 1) {
        SetLastError(ERROR_ACCESS_DENIED);
        return static_cast<DWORD>(-1);
    }
    return ResumeThread(thread);
}
bool execution_append(HANDLE file, HANDLE lifecycle, chast::DisplayDriverCompensationPhase phase, uint32_t index,
    const chast::DisplayDriverCompensationObservation& observation, std::string* error,
    const chast::DisplayAdapterExecutionResult* execution = nullptr,
    const chast::DisplayDesktopExecutionResult* desktop_execution = nullptr) {
    using Phase = chast::DisplayDriverCompensationPhase;
    require(execution_test_mode && state, "execution journal writes are restricted to the isolated coordinator fixture");
    fail_store_flush = (state->compensation_case == 9 && phase == Phase::AdapterIntent) ||
        (state->compensation_case == 10 && phase == Phase::AdapterDrained) ||
        (state->compensation_case == 11 && phase == Phase::AdapterConfirmed);
    short_store_write = (state->compensation_case == 26 && phase == Phase::AdapterIntent) ||
        (state->compensation_case == 27 && phase == Phase::AdapterDrained) ||
        (state->compensation_case == 28 && phase == Phase::AdapterConfirmed);
    if (state->desktop_case) {
        fail_store_flush = (state->desktop_case == 109 && phase == Phase::LayoutIntent) ||
            (state->desktop_case == 110 && phase == Phase::LayoutDrained) || (state->desktop_case == 111 && phase == Phase::LayoutConfirmed);
        short_store_write = (state->desktop_case == 126 && phase == Phase::LayoutIntent) ||
            (state->desktop_case == 127 && phase == Phase::LayoutDrained) || (state->desktop_case == 128 && phase == Phase::LayoutConfirmed);
    }
    const bool written = chast::append_display_driver_compensation_store(file, lifecycle, phase, index, observation, error, execution, desktop_execution);
    fail_store_flush = false; short_store_write = false;
    if (written) InterlockedExchange(&state->effect_observed, static_cast<LONG>(phase));
    else std::printf("execution append rejected phase=%u index=%u error=%s\n", UINT(phase), index,
        error && !error->empty() ? error->c_str() : "<none>");
    if (desktop_execution) std::printf("execution desktop result phase=%u submission=%u exit=%lu receipt=%d system_error=%lu\n",
        UINT(phase), UINT(desktop_execution->request.submission), desktop_execution->worker_exit_code,
        desktop_execution->receipt_valid, desktop_execution->request.system_error);
    return written;
}
} // namespace
#define process_is_elevated_administrator ::store_administrator
#define VirtualDisplayPackageGuard ::SessionPackageGuard
#define default_virtual_display_package_dir ::session_package_dir
#define verify_virtual_display_package ::session_verify_package
#define CreateProcessW ::execution_create_process
#define ResumeThread ::execution_resume_thread
#define append_display_driver_compensation_store ::execution_append
#include "../src/win/display_driver_compensation_execute.cc"
#undef append_display_driver_compensation_store
#undef ResumeThread
#undef CreateProcessW
#undef process_is_elevated_administrator
#undef VirtualDisplayPackageGuard
#undef default_virtual_display_package_dir
#undef verify_virtual_display_package

namespace {
struct LayoutBoundary {
    std::string fault;
    chast::DisplayUninstallTopology wanted;
    chast::display_topology::Snapshot all;
    std::vector<chast::VirtualDisplayAdapterRuntime> runtime;
    unsigned queries = 0, identities = 0, adapters = 0, validations = 0, submissions = 0;
} layout_boundary;
bool layout_query_mock(chast::display_topology::Snapshot& value, UINT flags, std::string*) {
    require(flags == QDC_ALL_PATHS, "layout restoration queries only exact current route candidates");
    ++layout_boundary.queries; value = layout_boundary.all;
    if (layout_boundary.fault == "query-failed") return false;
    if (layout_boundary.fault == "query-oversized") value.paths.resize(4097);
    if (layout_boundary.fault == "late-route" && layout_boundary.queries == 2) value.paths.pop_back();
    if (layout_boundary.fault == "active-query-mode" || (layout_boundary.fault == "late-active-mode" && layout_boundary.queries == 2))
        ++value.modes[0].sourceMode.position.x;
    if (layout_boundary.fault == "active-query-extra") { auto path = value.paths[0]; path.targetInfo.id = 99; value.paths.push_back(path); }
    return true;
}
bool layout_identity_mock(const DISPLAYCONFIG_PATH_INFO& path, std::wstring& interface_path, std::wstring& instance, std::string*) {
    ++layout_boundary.identities;
    const auto& wanted = layout_boundary.wanted;
    for (size_t i = 0; i < wanted.layout.paths.size(); ++i) if (wanted.layout.paths[i].targetInfo.id == path.targetInfo.id) {
        interface_path = wanted.interfaces[i]; instance = wanted.instances[i];
        if (layout_boundary.fault == "identity-failed") return false;
        if (layout_boundary.fault == "interface" || (layout_boundary.fault == "late-identity" && layout_boundary.identities == 4)) interface_path += L"changed";
        if (layout_boundary.fault == "instance") instance += L"changed";
        return true;
    }
    return false;
}
bool layout_adapter_mock(LUID luid, std::wstring& instance, std::string*) {
    ++layout_boundary.adapters;
    if (layout_boundary.fault == "adapter-failed") return false;
    instance = luid.LowPart == 10 ? layout_boundary.runtime[0].instance : L"pci\\physical";
    if (luid.LowPart == 10 && layout_boundary.fault == "stopped-adapter") instance = layout_boundary.runtime[1].instance;
    if (luid.LowPart == 10 && layout_boundary.fault == "external-adapter") instance = L"pci\\external";
    if (luid.LowPart == 9 && layout_boundary.fault == "physical-owned") instance = layout_boundary.runtime[0].instance;
    return true;
}
LONG WINAPI layout_set_mock(UINT paths, DISPLAYCONFIG_PATH_INFO* path, UINT modes, DISPLAYCONFIG_MODE_INFO* mode, UINT flags) {
    const bool validate = flags == (SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG);
    require(validate || flags == (SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG),
        "layout request never relaxes modes, saves database state or chooses another topology");
    require(paths && path && modes && mode, "headless or already restored desktop cannot issue an empty layout write");
    auto candidate = layout_boundary.wanted;
    candidate.layout.paths.assign(path, path + paths); candidate.layout.modes.assign(mode, mode + modes);
    std::vector<uint8_t> actual, expected;
    require(chast::encode_display_uninstall_topology(candidate, actual, nullptr) &&
        chast::encode_display_uninstall_topology(layout_boundary.wanted, expected, nullptr) && actual == expected,
        "validation and submission retain every original source, target, priority, position and complete signal mode");
    if (validate) {
        ++layout_boundary.validations;
        if (layout_boundary.fault == "validation-failed") return ERROR_BAD_CONFIGURATION;
        if (layout_boundary.fault == "validation-context") ++compensation_live_context.boot_id;
        if (layout_boundary.fault == "validation-mutates") mode[0].sourceMode.width = 640;
        return ERROR_SUCCESS;
    }
    ++layout_boundary.submissions;
    require(layout_boundary.queries == 2 && layout_boundary.validations == 1,
        "exact route identities are revalidated after nonmutating validation and before one layout write");
    if (execution_test_mode && state && state->desktop_case) {
        InterlockedIncrement(&state->commands);
        if (state->desktop_case == 105) {
            wchar_t executable_path[32768]{}; GetModuleFileNameW(nullptr, executable_path, 32768);
            std::wstring command = L"\"" + std::wstring(executable_path) + L"\" --desktop-action-descendant";
            STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
            require(CreateProcessW(executable_path, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child),
                "create only a job-inheriting desktop test descendant");
            InterlockedExchange(&state->descendant, child.dwProcessId); CloseHandle(child.hThread); CloseHandle(child.hProcess);
        } else {
            InterlockedExchange(&state->checkpoint, 2);
            const auto deadline = GetTickCount64() + 10000;
            while (!state->release && GetTickCount64() < deadline) Sleep(10);
            require(state->release != 0, "runner releases only the simulated SetDisplayConfig request");
            if (state->desktop_case != 112 && state->desktop_case != 113) InterlockedExchange(&state->desktop_effect, 1);
            InterlockedIncrement(&state->writes);
            if (state->desktop_case == 117) ExitProcess(77);
        }
    }
    return layout_boundary.fault == "submit-failed" ? ERROR_GEN_FAILURE : ERROR_SUCCESS;
}
}
#define process_is_elevated_administrator ::store_administrator
#define read_display_uninstall_context ::store_context
#define display_uninstall_desktop_ready ::session_desktop_ready
#define read_available_display_target_identity ::layout_identity_mock
#define read_display_adapter_instance ::layout_adapter_mock
#define query layout_query_mock
namespace chast::display_topology {
bool layout_query_mock(Snapshot& value, UINT flags, std::string* error) { return ::layout_query_mock(value, flags, error); }
}
#define SetDisplayConfig ::layout_set_mock
#include "../src/win/display_driver_layout_restore.cc"
#undef SetDisplayConfig
#undef query
#undef read_display_adapter_instance
#undef read_available_display_target_identity
#undef display_uninstall_desktop_ready
#undef read_display_uninstall_context
#undef process_is_elevated_administrator

namespace {
struct Mapping {
    Handle handle;
    explicit Mapping(const std::wstring& name, bool create) {
        handle.value = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(State), name.c_str())
                              : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
        if (handle.value) state = static_cast<State*>(MapViewOfFile(handle.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(State)));
        require(state != nullptr, "open isolated installer test state");
        if (create) *state = {};
    }
    ~Mapping() { if (state) UnmapViewOfFile(state); state = nullptr; }
};
std::wstring executable() { wchar_t path[32768]{}; GetModuleFileNameW(nullptr, path, 32768); return path; }
std::wstring map_name() { wchar_t name[256]{}; GetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", name, 256); return name; }
std::wstring package_name() { wchar_t name[32768]{}; GetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_FILE", name, 32768); return name; }
template<class F> bool until(F predicate, DWORD timeout_ms = 7000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    do { if (predicate()) return true; Sleep(10); } while (std::chrono::steady_clock::now() < deadline);
    return false;
}
void stop(DWORD pid) {
    if (!pid) return;
    Handle process; process.value = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (process.value && WaitForSingleObject(process.value, 0) == WAIT_TIMEOUT) {
        TerminateProcess(process.value, 99); WaitForSingleObject(process.value, 3000);
    }
}
bool file_locked() {
    Handle file; file.value = CreateFileW(package_name().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    return file.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION;
}
bool installer_tree_drained() {
    Handle job; job.value = OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, chast::display_installer_job_name);
    if (!job.value) return GetLastError() == ERROR_FILE_NOT_FOUND;
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
    return QueryInformationJobObject(job.value, JobObjectBasicAccountingInformation,
        &info, sizeof(info), nullptr) && info.ActiveProcesses == 0;
}
struct StoreDirectory {
    std::wstring root, old_program_data;
    explicit StoreDirectory(unsigned index) {
        wchar_t temp[32768]{}, old[32768]{};
        GetTempPathW(32768, temp);
        const auto length = GetEnvironmentVariableW(L"ProgramData", old, 32768);
        if (length && length < 32768) old_program_data.assign(old, length);
        root = (std::filesystem::path(temp) / (L"chast-driver-store-" + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(index))).wstring();
        require(CreateDirectoryW(root.c_str(), nullptr) && CreateDirectoryW((root + L"\\chast").c_str(), nullptr),
            "create a unique driver journal test directory");
        SetEnvironmentVariableW(L"CHAST_DRIVER_STORE_ROOT", root.c_str());
        SetEnvironmentVariableW(L"ProgramData", root.c_str());
    }
    ~StoreDirectory() {
        // Only fixture-created names in this unique directory are removed.
        DeleteFileW((root + L"\\chast\\display-driver.pending").c_str());
        DeleteFileW((root + L"\\chast\\display-driver.pending.last").c_str());
        DeleteFileW((root + L"\\chast\\display-driver.pending.compensation").c_str());
        DeleteFileW((root + L"\\chast\\display-driver.pending.compensation.coordinator").c_str());
        DeleteFileW((root + L"\\chast\\compensation-package").c_str());
        DeleteFileW((root + L"\\chast\\display-driver-lifecycle.pending").c_str());
        DeleteFileW((root + L"\\chast\\display-driver-lifecycle.pending.last").c_str());
        DeleteFileW((root + L"\\chast\\display-driver.transaction-gate").c_str());
        DeleteFileW((root + L"\\chast\\alias").c_str());
        RemoveDirectoryW((root + L"\\chast").c_str()); RemoveDirectoryW(root.c_str());
        SetEnvironmentVariableW(L"CHAST_DRIVER_STORE_ROOT", nullptr);
        SetEnvironmentVariableW(L"ProgramData", old_program_data.empty() ? nullptr : old_program_data.c_str());
    }
};
void store_tests() {
    using chast::DisplayDriverAction;
    using chast::DisplayDriverEffectJournal;
    {
        chast::driver_store_detail::AcknowledgmentFields acknowledgment{};
        constexpr char decision[] = "0123456789abcdef0123456789abcdef";
        constexpr char actor[] = "S-1-5-21-1-2-3-1001";
        constexpr char timestamp[] = "2026-12-01T00:00:00Z";
        std::memcpy(acknowledgment.decision_id, decision, sizeof(decision));
        std::memcpy(acknowledgment.actor_sid, actor, sizeof(actor));
        std::memcpy(acknowledgment.acknowledged_at, timestamp, sizeof(timestamp));
        DisplayDriverEffectJournal journal;
        journal.action = DisplayDriverAction::Install;
        journal.execution = 3;
        acknowledgment.kind = 1;
        require(!chast::driver_store_detail::acknowledgment_valid(acknowledgment, journal),
            "reader rejects unchanged-install acknowledgment at an execution phase the writer cannot create");
        journal.action = DisplayDriverAction::Stop;
        acknowledgment.kind = 2;
        require(chast::driver_store_detail::acknowledgment_valid(acknowledgment, journal),
            "reader still accepts the separately audited drained-stop acknowledgment phase");
    }
    unsigned index = 0;
    for (const auto* name : {L"prepared", L"intent", L"drained", L"terminal", L"torn", L"flush", L"corrupt", L"untrusted", L"hardlink", L"retire-retry"}) {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        DisplayDriverEffectJournal journal;
        std::string error;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error), "prepare journal baseline");
        Handle file;
        file.value = chast::create_display_driver_store(path, journal, &error);
        require(file.value != INVALID_HANDLE_VALUE && !chast::display_driver_disk_idle(), "created durable baseline blocks new display operations");
        require(chast::create_display_driver_store(path, journal, &error) == INVALID_HANDLE_VALUE,
            "a second transaction cannot overwrite existing evidence");
        require(!chast::recover_display_driver_store(path, &error), "live writer prevents a second recovery owner");
        const std::wstring scenario = name;
        if (scenario != L"prepared" && scenario != L"untrusted" && scenario != L"hardlink" && scenario != L"retire-retry") {
            journal.execution = 1;
            short_store_write = scenario == L"torn"; fail_store_flush = scenario == L"flush";
            const bool wrote = chast::append_display_driver_store(file.value, journal, &error);
            require(wrote == (!short_store_write && !fail_store_flush), "intent write reports short write and flush failures");
            short_store_write = fail_store_flush = false;
        }
        if (scenario == L"drained" || scenario == L"terminal") {
            journal.execution = 3;
            require(chast::append_display_driver_store(file.value, journal, &error), "record process drain independently of device effect");
            if (scenario == L"terminal") {
                require(chast::display_driver_effect_ready(journal, &error, [&] { return driver_probe(DisplayDriverAction::Install, true); }) &&
                    chast::append_display_driver_store(file.value, journal, &error), "flush terminal effect before retiring pending name");
            }
        }
        if (scenario == L"corrupt") {
            LARGE_INTEGER start{}; DWORD written = 0; BYTE byte = 0;
            require(SetFilePointerEx(file.value, start, nullptr, FILE_BEGIN) && WriteFile(file.value, &byte, 1, &written, nullptr), "inject damaged header into test record only");
        }
        CloseHandle(file.value); file.value = nullptr;
        if (scenario == L"hardlink") require(CreateHardLinkW((dir.root + L"\\chast\\alias").c_str(), path.c_str(), nullptr), "create test-only hardlink for journal rejection");
        deny_store_file = scenario == L"untrusted";
        int reads = 0;
        const auto reader = [&] { ++reads; return driver_probe(DisplayDriverAction::Install, true); };
        const bool expected = scenario == L"prepared" || scenario == L"drained" || scenario == L"terminal" || scenario == L"retire-retry";
        Handle blocking_last;
        if (scenario == L"retire-retry") {
            blocking_last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            require(blocking_last.value != INVALID_HANDLE_VALUE && !chast::recover_display_driver_store(path, &error, reader) &&
                !chast::display_driver_disk_idle(), "failed terminal rename retains pending record for explicit retry");
            CloseHandle(blocking_last.value); blocking_last.value = nullptr;
        }
        const bool recovered = chast::recover_display_driver_store(path, &error, reader);
        deny_store_file = false;
        if (recovered != expected) std::printf("store %ls: %s\n", name, error.c_str());
        require(recovered == expected, "recovery only reconciles proved execution with intact trusted evidence");
        require(chast::display_driver_disk_idle() == expected, "uncertain or corrupt records remain blocking after all old handles close");
        require(reads == (scenario == L"drained" ? 2 : 0), "unknown execution cannot be promoted by observing a new device");
        if (expected) {
            Handle last; last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | READ_CONTROL,
                FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            DisplayDriverEffectJournal saved;
            require(last.value != INVALID_HANDLE_VALUE && chast::load_display_driver_store(last.value, saved, &error) &&
                saved.outcome == (scenario == L"prepared" || scenario == L"retire-retry" ? 1 : 2), "terminal result remains available in last record");
        }
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error),
            "prepare a CDP1 compatibility fixture");
        chast::driver_store_detail::FrameV1 legacy{};
        legacy.sequence = 1;
        legacy.journal = journal;
        legacy.checksum = chast::driver_store_detail::hash_record(legacy);
        Handle file;
        file.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create isolated CDP1 journal");
        DWORD bytes = 0;
        require(WriteFile(file.value, &legacy, sizeof(legacy), &bytes, nullptr) &&
                    bytes == sizeof(legacy) && FlushFileBuffers(file.value),
            "write a byte-accurate CDP1 baseline frame");
        CloseHandle(file.value);
        file.value = nullptr;
        require(chast::recover_display_driver_store(path, &error) && chast::display_driver_disk_idle(),
            "CDP1 baseline is recovered and appended without changing its frame format");
        Handle last;
        last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | READ_CONTROL,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        DisplayDriverEffectJournal recovered;
        require(last.value != INVALID_HANDLE_VALUE &&
                    chast::load_display_driver_store(last.value, recovered, &error) &&
                    recovered.outcome == 1,
            "the recovered CDP1 result remains readable after retirement");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error),
            "prepare a CDP2 compatibility fixture");
        chast::VirtualDisplayInstallRecord previous;
        previous.package_version = "previous";
        previous.package_sha256 = std::string(64, 'd');
        previous.installed_at = "2024-01-01T00:00:00Z";
        chast::VirtualDisplayInstallRecord resulting;
        resulting.package_version = "next";
        resulting.package_sha256 = std::string(64, 'e');
        resulting.installed_at = "2026-11-29T00:00:00Z";
        resulting.transaction_id = std::string(32, '4');
        resulting.owned = true;
        chast::DisplayDriverInstallMetadata metadata;
        metadata.transaction_id = resulting.transaction_id;
        metadata.package_sha256 = resulting.package_sha256;
        metadata.previous_present = true;
        metadata.previous_record_json = chast::virtual_display_install_json(previous);
        metadata.resulting_record_json = chast::virtual_display_install_json(resulting);
        chast::driver_store_detail::FrameV2 frames[3]{};
        require(chast::driver_store_detail::pack_install(&metadata, frames[0].install),
            "encode CDP2 install ownership metadata");
        frames[0].sequence = 1;
        frames[0].journal = journal;
        frames[1] = frames[0];
        frames[1].sequence = 2;
        frames[1].journal.execution = 1;
        frames[2] = frames[1];
        frames[2].sequence = 3;
        frames[2].journal.execution = 3;
        for (auto& frame : frames) frame.checksum = chast::driver_store_detail::hash_record(frame);

        Handle file;
        file.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create isolated CDP2 journal");
        DWORD bytes = 0;
        require(WriteFile(file.value, frames, sizeof(frames), &bytes, nullptr) &&
                    bytes == sizeof(frames) && FlushFileBuffers(file.value),
            "write byte-accurate CDP2 baseline, intent and drained frames");
        CloseHandle(file.value);
        file.value = nullptr;
        unsigned reads = 0, commits = 0;
        const auto reader = [&] { ++reads; return driver_probe(DisplayDriverAction::Install, true); };
        const auto commit = [&](const chast::DisplayDriverInstallMetadata& loaded, std::string*) {
            ++commits;
            return loaded.transaction_id == metadata.transaction_id &&
                loaded.package_sha256 == metadata.package_sha256 &&
                loaded.previous_record_json == metadata.previous_record_json &&
                loaded.resulting_record_json == metadata.resulting_record_json;
        };
        require(chast::recover_display_driver_store(path, &error, reader, {}, commit) &&
                    chast::display_driver_disk_idle() && reads == 2 && commits == 1,
            "CDP2 appends a confirmed effect in its original format and commits install ownership");
        Handle last;
        last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | READ_CONTROL,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        chast::DisplayDriverEffectJournal recovered;
        chast::DisplayDriverInstallMetadata saved;
        bool metadata_present = false;
        require(last.value != INVALID_HANDLE_VALUE &&
                    chast::load_display_driver_store(last.value, recovered, &error) &&
                    recovered.outcome == 2 &&
                    chast::load_display_driver_store_install(last.value, saved,
                        &metadata_present, &error) && metadata_present &&
                    saved.transaction_id == metadata.transaction_id,
            "retired CDP2 keeps both terminal effect and ownership metadata readable");
        CloseHandle(last.value);
        last.value = nullptr;

        file.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create a second isolated legacy unknown-install journal");
        DWORD unknown_bytes = 0;
        require(WriteFile(file.value, frames, sizeof(chast::driver_store_detail::FrameV2) * 2,
                    &unknown_bytes, nullptr) &&
                    unknown_bytes == sizeof(chast::driver_store_detail::FrameV2) * 2 &&
                    FlushFileBuffers(file.value),
            "write a CDP2 unknown-install intent for acknowledgment compatibility checks");
        CloseHandle(file.value);
        file.value = nullptr;
        unsigned acknowledgment_reads = 0;
        require(!chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    [&] { ++acknowledgment_reads; return driver_probe(DisplayDriverAction::Install, false); }) &&
                    acknowledgment_reads == 0 && !chast::display_driver_disk_idle(),
            "CDP2 unknown execution remains pending without scans because it cannot hold a CDP3 audit frame");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        chast::DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal,
                    {DisplayDriverAction::Install,
                     driver_probe(DisplayDriverAction::Install, false)}, &error),
            "prepare a CDP3 compatibility acknowledgment fixture");
        chast::driver_store_detail::FrameV3 frames[2]{};
        frames[0].sequence = 1;
        frames[0].journal = journal;
        frames[1] = frames[0];
        frames[1].sequence = 2;
        frames[1].journal.execution = 1;
        for (auto& frame : frames) frame.checksum = chast::driver_store_detail::hash_record(frame);
        Handle file;
        file.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create an isolated legacy CDP3 install journal");
        DWORD bytes = 0;
        require(WriteFile(file.value, frames, sizeof(frames), &bytes, nullptr) &&
                    bytes == sizeof(frames) && FlushFileBuffers(file.value),
            "write byte-accurate CDP3 baseline and unknown-install frames");
        CloseHandle(file.value); file.value = nullptr;
        unsigned reads = 0;
        chast::DisplayDriverRecoveryAcknowledgment decision;
        require(chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    [&] { ++reads; return driver_probe(DisplayDriverAction::Install, false); },
                    &decision) && reads == 2 && chast::display_driver_disk_idle(),
            "CDP3 unknown-install audit remains readable and writable after introducing CDP4");
        Handle last;
        last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        chast::DisplayDriverRecoveryAcknowledgment saved;
        bool present = false;
        require(last.value != INVALID_HANDLE_VALUE &&
                chast::load_display_driver_store_acknowledgment(last.value, saved, &present, &error) &&
                present && saved.kind == 1 && saved.decision_id == decision.decision_id,
            "retired CDP3 keeps its original frame format and administrator audit decision");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        chast::VirtualDisplayInstallRecord previous;
        previous.package_version = "previous";
        previous.package_sha256 = std::string(64, 'b');
        previous.installed_at = "2024-01-01T00:00:00Z";
        previous.owned = false;
        chast::VirtualDisplayInstallRecord resulting;
        resulting.package_version = "next";
        resulting.package_sha256 = std::string(64, 'a');
        resulting.installed_at = "2026-11-29T00:00:00Z";
        resulting.transaction_id = std::string(32, '2');
        resulting.owned = true;
        chast::DisplayDriverInstallMetadata metadata;
        metadata.transaction_id = resulting.transaction_id;
        metadata.package_sha256 = resulting.package_sha256;
        metadata.previous_present = true;
        metadata.previous_record_json = chast::virtual_display_install_json(previous);
        metadata.resulting_record_json = chast::virtual_display_install_json(resulting);
        chast::DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error), "prepare install ownership journal");
        Handle file;
        file.value = chast::create_display_driver_store(path, journal, &error, &metadata);
        require(file.value != INVALID_HANDLE_VALUE, "persist install identity, package digest and prior owned record before launch");
        chast::DisplayDriverInstallMetadata loaded;
        bool present = false;
        require(chast::load_display_driver_store_install(file.value, loaded, &present, &error) && present &&
            loaded.transaction_id == metadata.transaction_id && loaded.package_sha256 == metadata.package_sha256 &&
            loaded.previous_present && loaded.previous_record_json == metadata.previous_record_json &&
            loaded.resulting_record_json == metadata.resulting_record_json,
            "durable install metadata survives a fresh journal read");
        bool premature_commit = false;
        require(!chast::commit_display_driver_store_install(file.value, &error,
            [&](const auto&, std::string*) { premature_commit = true; return true; }) && !premature_commit,
            "ownership cannot commit before the install effect is terminal");
        journal.execution = 1;
        require(chast::append_display_driver_store(file.value, journal, &error), "persist install execution intent");
        journal.execution = 3;
        require(chast::append_display_driver_store(file.value, journal, &error), "persist drained install process tree");
        CloseHandle(file.value);
        file.value = nullptr;
        unsigned reads = 0, commits = 0;
        const auto reader = [&] { ++reads; return driver_probe(DisplayDriverAction::Install, true); };
        const auto commit = [&](const chast::DisplayDriverInstallMetadata& value, std::string* detail) {
            ++commits;
            const bool matches = value.transaction_id == metadata.transaction_id &&
                value.package_sha256 == metadata.package_sha256 && value.previous_present &&
                value.previous_record_json == metadata.previous_record_json &&
                value.resulting_record_json == metadata.resulting_record_json;
            if (detail) *detail = commits == 1 ? "injected ownership-record write failure" : std::string();
            return matches && commits > 1;
        };
        require(!chast::recover_display_driver_store(path, &error, reader, {}, commit) &&
            !chast::display_driver_disk_idle(), "failed ownership write leaves the confirmed transaction pending");
        require(chast::recover_display_driver_store(path, &error, reader, {}, commit) &&
            chast::display_driver_disk_idle() && reads == 2 && commits == 2,
            "fresh recovery retries ownership commit without repeating device observation");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error),
            "prepare unknown install for an unchanged-baseline acknowledgment");
        chast::VirtualDisplayInstallRecord resulting;
        resulting.package_version = "test-version";
        resulting.package_sha256 = std::string(64, 'c');
        resulting.installed_at = chast::virtual_display_timestamp_utc();
        resulting.transaction_id = std::string(32, '3');
        resulting.owned = true;
        chast::DisplayDriverInstallMetadata metadata;
        metadata.transaction_id = resulting.transaction_id;
        metadata.package_sha256 = resulting.package_sha256;
        metadata.resulting_record_json = chast::virtual_display_install_json(resulting);
        Handle file;
        file.value = chast::create_display_driver_store(path, journal, &error, &metadata);
        require(file.value != INVALID_HANDLE_VALUE, "persist install ownership evidence before unknown execution");
        journal.execution = 1;
        require(chast::append_display_driver_store(file.value, journal, &error),
            "persist the install execution intent before administrator review");
        CloseHandle(file.value);
        file.value = nullptr;

        unsigned reads = 0;
        chast::DisplayDriverRecoveryAcknowledgment decision;
        const auto unchanged = [&] {
            ++reads;
            return driver_probe(DisplayDriverAction::Install, false);
        };
        require(chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    unchanged, &decision) && reads == 2 && chast::display_driver_disk_idle(),
            "administrator acknowledgment retires only two complete unchanged baseline scans");
        require(decision.decision_id.size() == 32 && decision.actor_sid.starts_with("S-") &&
                    decision.acknowledged_at.size() == 20,
            "administrator decision retains an ID, actor SID and UTC timestamp");
        Handle last;
        last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | READ_CONTROL,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        chast::DisplayDriverRecoveryAcknowledgment saved;
        bool present = false;
        require(last.value != INVALID_HANDLE_VALUE &&
                    chast::load_display_driver_store_acknowledgment(last.value, saved, &present, &error) &&
                    present && saved.decision_id == decision.decision_id &&
                    saved.actor_sid == decision.actor_sid &&
                    saved.acknowledged_at == decision.acknowledged_at,
            "the terminal journal preserves the administrator's exact acknowledgment");
    }
    for (const auto* scenario : {L"changed", L"scan-error"}) {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error),
            "prepare an unknown install for fail-closed acknowledgment tests");
        Handle file;
        file.value = chast::create_display_driver_store(path, journal, &error);
        require(file.value != INVALID_HANDLE_VALUE, "create isolated unknown-install journal");
        journal.execution = 1;
        require(chast::append_display_driver_store(file.value, journal, &error),
            "persist isolated unknown-install intent");
        CloseHandle(file.value);
        file.value = nullptr;

        unsigned reads = 0;
        const std::wstring kind = scenario;
        const auto changing = [&] {
            ++reads;
            auto probe = driver_probe(DisplayDriverAction::Install, kind == L"changed" && reads == 2);
            if (kind == L"scan-error") probe.scan_error = "injected incomplete device scan";
            return probe;
        };
        require(!chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    changing) && reads == 2 && !chast::display_driver_disk_idle(),
            "device changes or incomplete scans leave an unknown install pending");
    }
    for (const auto action : {DisplayDriverAction::Stop, DisplayDriverAction::Remove}) {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        const auto lifecycle_path = chast::display_driver_lifecycle_pending_path();
        std::string error;
        const auto original = driver_probe(DisplayDriverAction::Stop, false);
        const auto operation_id = chast::new_display_driver_lifecycle_id(&error);
        Handle lifecycle;
        lifecycle.value = chast::create_display_driver_lifecycle_store(
            lifecycle_path, operation_id, original, &error);
        require(lifecycle.value != INVALID_HANDLE_VALUE,
            "create the lifecycle required for a durable uninstall command");
        if (action == DisplayDriverAction::Remove) {
            const auto stopped = driver_probe(DisplayDriverAction::Stop, true);
            require(chast::append_display_driver_lifecycle_store(lifecycle.value,
                        chast::DisplayDriverLifecyclePhase::StopConfirmed, stopped, &error) &&
                    chast::append_display_driver_lifecycle_store(lifecycle.value,
                        chast::DisplayDriverLifecyclePhase::RemoveIntent, stopped, &error),
                "advance lifecycle before preparing a durable remove command");
        }
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal,
                    {action, action == DisplayDriverAction::Stop ? original : driver_probe(action, false)}, &error),
            "prepare an unknown stop/remove transaction");
        Handle file;
        require(chast::create_display_driver_store(path, journal, &error) == INVALID_HANDLE_VALUE,
            "a durable stop/remove command cannot be created without its shared lifecycle capability");
        file.value = chast::create_display_driver_store(path, journal, &error,
            nullptr, lifecycle.value, operation_id);
        require(file.value != INVALID_HANDLE_VALUE, "create isolated stop/remove journal");
        journal.execution = 1;
        require(chast::append_display_driver_store(file.value, journal, &error),
            "persist stop/remove execution intent");
        CloseHandle(file.value);
        file.value = nullptr;
        unsigned reads = 0;
        require(!chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    [&] { ++reads; return driver_probe(action, false); }) &&
                    reads == 0 && !chast::display_driver_disk_idle(),
            "unchanged-install acknowledgment refuses unknown stop and remove operations");
        CloseHandle(lifecycle.value); lifecycle.value = nullptr;
    }
    for (const auto action : {DisplayDriverAction::Stop, DisplayDriverAction::Remove}) {
      for (const LONG execution : {LONG(1), LONG(3)}) {
        StoreDirectory dir(++index);
        const auto command_path = chast::display_driver_pending_path();
        const auto lifecycle_path = chast::display_driver_lifecycle_pending_path();
        const auto original = driver_probe(DisplayDriverAction::Stop, false);
        const auto stopped = driver_probe(DisplayDriverAction::Stop, true);
        const auto command_baseline = action == DisplayDriverAction::Stop ? original : stopped;
        const auto observed = command_baseline;
        std::string error;
        const auto operation_id = chast::new_display_driver_lifecycle_id(&error);
        Handle lifecycle;
        lifecycle.value = chast::create_display_driver_lifecycle_store(
            lifecycle_path, operation_id, original, &error);
        require(lifecycle.value != INVALID_HANDLE_VALUE,
            "create a matching lifecycle before persisting an unknown uninstall command");
        if (action == DisplayDriverAction::Remove) {
            require(chast::append_display_driver_lifecycle_store(lifecycle.value,
                        chast::DisplayDriverLifecyclePhase::StopConfirmed, stopped, &error) &&
                    chast::append_display_driver_lifecycle_store(lifecycle.value,
                        chast::DisplayDriverLifecyclePhase::RemoveIntent, stopped, &error),
                "advance the matching lifecycle to remove intent before creating remove evidence");
        }
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {action, command_baseline}, &error),
            "prepare an unknown lifecycle-bound uninstall command");
        Handle command;
        command.value = chast::create_display_driver_store(command_path, journal, &error,
            nullptr, lifecycle.value, operation_id);
        require(command.value != INVALID_HANDLE_VALUE,
            "persist command intent only with its matching lifecycle capability");
        if (execution == 3) {
            journal.execution = 1;
            require(chast::append_display_driver_store(command.value, journal, &error),
                "persist execution intent before the process-drained marker");
        }
        journal.execution = execution;
        require(chast::append_display_driver_store(command.value, journal, &error),
            "persist unknown stop/remove execution intent");
        CloseHandle(command.value); command.value = nullptr;
        CloseHandle(lifecycle.value); lifecycle.value = nullptr;
        unsigned reads = 0;
        chast::DisplayDriverRecoveryAcknowledgment decision;
        require(!chast::recover_display_driver_store(command_path, &error,
                    [&] { ++reads; return observed; },
                    [](const auto&, std::string*) { return true; }) &&
                reads == (execution == 1 ? 0u : 1u),
            "ordinary recovery refuses to infer an effect from unknown or unconfirmed command execution");
        require(chast::acknowledge_unknown_uninstall_driver_store(command_path, &error,
                    [&] { ++reads; return observed; }, &decision) &&
                reads == (execution == 1 ? 2u : 3u) &&
                decision.kind == 2 && decision.decision_id.size() == 32 &&
                decision.actor_sid.starts_with("S-") && decision.acknowledged_at.size() == 20,
            "explicit uninstall review records a stable state and administrator decision");
        require(!chast::display_driver_disk_idle(),
            "command acknowledgment alone leaves the shared uninstall lifecycle blocking operations");
        Handle last;
        last.value = CreateFileW((command_path + L".last").c_str(), GENERIC_READ | READ_CONTROL,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        chast::DisplayDriverRecoveryAcknowledgment saved;
        bool present = false;
        require(last.value != INVALID_HANDLE_VALUE &&
                chast::load_display_driver_store_acknowledgment(last.value, saved, &present, &error) &&
                present && saved.kind == 2 && saved.decision_id == decision.decision_id,
            "retired unknown stop/remove command retains its precise audited decision");
        CloseHandle(last.value); last.value = nullptr;
        chast::DisplayDriverLifecycleAcknowledgment lifecycle_decision;
        require(chast::recover_display_driver_lifecycle_store(lifecycle_path, &error, true,
                    [&] { return observed; }, &lifecycle_decision) && chast::display_driver_disk_idle(),
            "the explicit command review allows a separate lifecycle completion or abandonment decision");
      }
    }
    {
        StoreDirectory dir(++index);
        const auto command_path = chast::display_driver_pending_path();
        const auto lifecycle_path = chast::display_driver_lifecycle_pending_path();
        const auto original = driver_probe(chast::DisplayDriverAction::Stop, false);
        std::string error;
        const auto operation_id = chast::new_display_driver_lifecycle_id(&error);
        Handle lifecycle;
        lifecycle.value = chast::create_display_driver_lifecycle_store(lifecycle_path,
            operation_id, original, &error);
        DisplayDriverEffectJournal journal;
        require(lifecycle.value != INVALID_HANDLE_VALUE &&
                chast::prepare_display_driver_effect(journal,
                    {DisplayDriverAction::Stop, original}, &error),
            "prepare a fail-closed unknown stop recovery fixture");
        Handle command;
        command.value = chast::create_display_driver_store(command_path, journal, &error,
            nullptr, lifecycle.value, operation_id);
        journal.execution = 1;
        require(command.value != INVALID_HANDLE_VALUE &&
                chast::append_display_driver_store(command.value, journal, &error),
            "persist unknown stop intent for unstable-observation coverage");
        CloseHandle(command.value); command.value = nullptr;
        CloseHandle(lifecycle.value); lifecycle.value = nullptr;
        unsigned reads = 0;
        const auto unstable = [&] {
            ++reads;
            auto probe = reads == 1 ? original : driver_probe(DisplayDriverAction::Stop, true);
            return probe;
        };
        require(!chast::acknowledge_unknown_uninstall_driver_store(command_path, &error,
                    unstable) && reads == 2 && !chast::display_driver_disk_idle(),
            "changed or incomplete observations cannot retire unknown uninstall command evidence");
    }
    {
        StoreDirectory dir(++index);
        const auto command_path = chast::display_driver_pending_path();
        const auto lifecycle_path = chast::display_driver_lifecycle_pending_path();
        const auto baseline = driver_probe(DisplayDriverAction::Stop, false);
        std::string error;
        Handle lifecycle;
        lifecycle.value = chast::create_display_driver_lifecycle_store(lifecycle_path,
            chast::new_display_driver_lifecycle_id(&error), baseline, &error);
        require(lifecycle.value != INVALID_HANDLE_VALUE,
            "create a current lifecycle to check legacy command binding migration");
        chast::DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal,
                    {DisplayDriverAction::Stop, baseline}, &error),
            "prepare a legacy unbound stop command");
        chast::driver_store_detail::FrameV3 frames[2]{};
        frames[0].sequence = 1;
        frames[0].journal = journal;
        frames[1] = frames[0];
        frames[1].sequence = 2;
        frames[1].journal.execution = 1;
        for (auto& frame : frames) frame.checksum = chast::driver_store_detail::hash_record(frame);
        Handle pending;
        pending.value = CreateFileW(command_path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        DWORD bytes = 0;
        require(pending.value != INVALID_HANDLE_VALUE &&
                WriteFile(pending.value, frames, sizeof(frames), &bytes, nullptr) && bytes == sizeof(frames) &&
                FlushFileBuffers(pending.value),
            "persist a byte-accurate CDP3 unknown stop without an operation ID");
        CloseHandle(pending.value); pending.value = nullptr;
        unsigned scans = 0;
        require(!chast::recover_display_driver_store(command_path, &error) &&
                !chast::acknowledge_unknown_uninstall_driver_store(command_path, &error,
                    [&] { ++scans; return baseline; }) && scans == 0 &&
                !chast::display_driver_disk_idle(),
            "legacy unbound command is not guessed onto a current lifecycle or audited away");
        CloseHandle(lifecycle.value); lifecycle.value = nullptr;
    }
    {
        StoreDirectory dir(++index);
        const auto command_path = chast::display_driver_pending_path();
        const auto lifecycle_path = chast::display_driver_lifecycle_pending_path();
        const auto original = driver_probe(DisplayDriverAction::Stop, false);
        std::string error;
        const auto operation_id = chast::new_display_driver_lifecycle_id(&error);
        Handle lifecycle;
        lifecycle.value = chast::create_display_driver_lifecycle_store(lifecycle_path,
            operation_id, original, &error);
        DisplayDriverEffectJournal journal;
        require(lifecycle.value != INVALID_HANDLE_VALUE &&
                chast::prepare_display_driver_effect(journal,
                    {DisplayDriverAction::Stop, original}, &error),
            "prepare unknown uninstall acknowledgment-retirement retry fixture");
        Handle command;
        command.value = chast::create_display_driver_store(command_path, journal, &error,
            nullptr, lifecycle.value, operation_id);
        journal.execution = 1;
        require(command.value != INVALID_HANDLE_VALUE &&
                chast::append_display_driver_store(command.value, journal, &error),
            "persist lifecycle-bound unknown stop intent for acknowledgment retry");
        CloseHandle(command.value); command.value = nullptr;
        CloseHandle(lifecycle.value); lifecycle.value = nullptr;
        Handle blocking_last;
        blocking_last.value = CreateFileW((command_path + L".last").c_str(), GENERIC_READ | GENERIC_WRITE,
            0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(blocking_last.value != INVALID_HANDLE_VALUE,
            "block only the isolated uninstall command terminal-result destination");
        unsigned reads = 0;
        const auto unchanged = [&] {
            ++reads;
            return original;
        };
        chast::DisplayDriverRecoveryAcknowledgment decision;
        require(!chast::acknowledge_unknown_uninstall_driver_store(command_path, &error,
                    unchanged, &decision) && reads == 2 && !chast::display_driver_disk_idle(),
            "failed uninstall command retirement retains the flushed audit decision and pending name");
        CloseHandle(blocking_last.value); blocking_last.value = nullptr;
        chast::DisplayDriverRecoveryAcknowledgment saved;
        bool present = false;
        {
            Handle pending;
            pending.value = CreateFileW(command_path.c_str(), GENERIC_READ | READ_CONTROL,
                FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            require(pending.value != INVALID_HANDLE_VALUE &&
                    chast::load_display_driver_store_acknowledgment(pending.value, saved,
                        &present, &error) && present && saved.kind == 2,
                "failed rename leaves the precise uninstall acknowledgment durable for retry");
        }
        require(chast::acknowledge_unknown_uninstall_driver_store(command_path, &error,
                    unchanged, &decision) && reads == 2 &&
                decision.decision_id == saved.decision_id && !chast::display_driver_disk_idle(),
            "uninstall retry retires the saved decision without rescanning or issuing a second decision");
        chast::DisplayDriverLifecycleAcknowledgment lifecycle_decision;
        require(chast::recover_display_driver_lifecycle_store(lifecycle_path, &error, true,
                    unchanged, &lifecycle_decision) && chast::display_driver_disk_idle(),
            "the separately audited lifecycle can be abandoned after command acknowledgment retry");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error),
            "prepare acknowledgment-retirement retry fixture");
        Handle file;
        file.value = chast::create_display_driver_store(path, journal, &error);
        require(file.value != INVALID_HANDLE_VALUE, "create acknowledgment-retirement journal");
        journal.execution = 1;
        require(chast::append_display_driver_store(file.value, journal, &error),
            "persist acknowledgment-retirement intent");
        CloseHandle(file.value);
        file.value = nullptr;
        Handle blocking_last;
        blocking_last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | GENERIC_WRITE,
            0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(blocking_last.value != INVALID_HANDLE_VALUE,
            "block only the isolated terminal-result destination");
        unsigned reads = 0;
        const auto unchanged = [&] {
            ++reads;
            return driver_probe(DisplayDriverAction::Install, false);
        };
        chast::DisplayDriverRecoveryAcknowledgment decision;
        require(!chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    unchanged, &decision) && reads == 2 && !chast::display_driver_disk_idle(),
            "failed terminal rename keeps the flushed acknowledgment and pending name");
        CloseHandle(blocking_last.value);
        blocking_last.value = nullptr;
        chast::DisplayDriverRecoveryAcknowledgment saved;
        bool present = false;
        {
            Handle pending;
            pending.value = CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL,
                FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            require(pending.value != INVALID_HANDLE_VALUE &&
                        chast::load_display_driver_store_acknowledgment(pending.value, saved,
                            &present, &error) && present,
                "failed rename leaves the durable acknowledgment available for retry");
        }
        require(chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    unchanged, &decision) && reads == 2 && chast::display_driver_disk_idle() &&
                    decision.decision_id == saved.decision_id,
            "retry retires the saved decision without rescanning or creating another decision");
    }
    {
        StoreDirectory dir(++index); const auto path = chast::display_driver_pending_path(); std::string error;
        for (int repeat = 0; repeat < 2; ++repeat) {
            DisplayDriverEffectJournal journal;
            require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
                driver_probe(DisplayDriverAction::Install, false)}, &error), "prepare sequential durable transactions");
            Handle file; file.value = chast::create_display_driver_store(path, journal, &error);
            require(file.value != INVALID_HANDLE_VALUE, "completed transaction allows a fresh no-replace journal");
            CloseHandle(file.value); file.value = nullptr;
            require(chast::recover_display_driver_store(path, &error), "successive completion replaces only the previous last-result record");
        }
    }
    {
        StoreDirectory dir(++index); std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error), "prepare trust refusal fixture");
        deny_store_directory = true;
        require(chast::create_display_driver_store(chast::display_driver_pending_path(), journal, &error) == INVALID_HANDLE_VALUE &&
            chast::display_driver_disk_idle(), "untrusted directory refusal creates no driver journal");
        deny_store_directory = false; deny_store_hardening = true;
        require(chast::create_display_driver_store(chast::display_driver_pending_path(), journal, &error) == INVALID_HANDLE_VALUE &&
            chast::display_driver_disk_idle() && GetFileAttributesW(chast::display_driver_pending_path().c_str()) == INVALID_FILE_ATTRIBUTES,
            "failed hardening leaves no final pending journal to block future work");
        deny_store_hardening = false;
    }
    std::printf("driver journal filesystem scenarios: %u/%u PASS\n", index, index);
}
void lifecycle_store_tests() {
    unsigned index = 0;
    {
        StoreDirectory dir(++index);
        const auto destination = chast::display_driver_lifecycle_pending_path();
        std::wstring staged;
        std::string error;
        Handle file;
        file.value = chast::create_staged_machine_state_file(destination, staged, &error);
        const BYTE payload[] = {0x43, 0x44, 0x4c, 0x33};
        DWORD written = 0;
        require(file.value != INVALID_HANDLE_VALUE && WriteFile(file.value, payload, sizeof(payload), &written, nullptr) &&
            written == sizeof(payload) && FlushFileBuffers(file.value),
            "prepare a durable isolated staged journal for post-rename identity failure injection");
        fail_published_identity = true;
        require(!chast::publish_staged_machine_state_file(file.value, staged, destination, &error),
            "post-rename identity failure is reported after the destination has been published");
        chast::discard_staged_machine_state_file(file.value, staged);
        require(GetFileAttributesW(destination.c_str()) != INVALID_FILE_ATTRIBUTES,
            "staged cleanup preserves the published recovery journal after post-rename verification failure");
        CloseHandle(file.value); file.value = nullptr;
        require(DeleteFileW(destination.c_str()) != FALSE, "remove only the isolated published-journal fixture");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_lifecycle_pending_path();
        const auto baseline = driver_probe(chast::DisplayDriverAction::Stop, false);
        const auto operation_id = chast::new_display_driver_lifecycle_id(nullptr);
        std::string error;
        chast::DisplayDriverEffectJournal competing_command;
        require(chast::prepare_display_driver_effect(competing_command,
            {chast::DisplayDriverAction::Install,
             driver_probe(chast::DisplayDriverAction::Install, false)}, &error),
            "prepare a driver command that races lifecycle creation");
        Handle command;
        command.value = chast::create_display_driver_store(chast::display_driver_pending_path(),
            competing_command, &error);
        require(command.value != INVALID_HANDLE_VALUE &&
            chast::create_display_driver_lifecycle_store(path, operation_id, baseline, &error) == INVALID_HANDLE_VALUE,
            "the machine transaction gate prevents lifecycle creation over a pending driver command");
        CloseHandle(command.value); command.value = nullptr;
        require(chast::recover_display_driver_store(chast::display_driver_pending_path(), &error),
            "the never-launched competing command can be reconciled without executing a driver operation");
        Handle file;
        file.value = chast::create_display_driver_lifecycle_store(path, operation_id, baseline, &error);
        require(file.value != INVALID_HANDLE_VALUE && !chast::display_driver_disk_idle(),
            "durable lifecycle intent blocks all new display changes before stop begins");
        require(!chast::recover_display_driver_lifecycle_store(path, &error),
            "a live lifecycle owner prevents concurrent recovery");
        chast::DisplayDriverLifecycleState saved;
        require(chast::load_display_driver_lifecycle_store(file.value, saved, &error) &&
            saved.operation_id == operation_id && saved.phase == chast::DisplayDriverLifecyclePhase::StopIntent &&
            chast::same_virtual_display_inventory(saved.baseline, baseline),
            "initial lifecycle identity and complete baseline survive a fresh read");
        chast::DisplayDriverEffectJournal unauthorized_command;
        require(chast::prepare_display_driver_effect(unauthorized_command,
            {chast::DisplayDriverAction::Stop, baseline}, &error) &&
            chast::create_display_driver_store(chast::display_driver_pending_path(),
                unauthorized_command, &error) == INVALID_HANDLE_VALUE,
            "an unrelated driver command cannot cross the pending lifecycle marker");
        auto wrong_operation_id = operation_id;
        wrong_operation_id[0] = wrong_operation_id[0] == 'a' ? 'b' : 'a';
        require(chast::create_display_driver_store(chast::display_driver_pending_path(),
                    unauthorized_command, &error, nullptr, file.value, wrong_operation_id) == INVALID_HANDLE_VALUE,
            "a valid lifecycle handle cannot be paired with a different operation ID");
        Handle lifecycle_command;
        lifecycle_command.value = chast::create_display_driver_store(chast::display_driver_pending_path(),
            unauthorized_command, &error, nullptr, file.value, operation_id);
        require(lifecycle_command.value != INVALID_HANDLE_VALUE,
            "only the matching lifecycle handle and operation identity can authorize its stop command");
        chast::driver_store_detail::Frame persisted{};
        uint64_t persisted_count = 0;
        std::string binding_error;
        require(chast::driver_store_detail::read(lifecycle_command.value, persisted,
                    persisted_count, &binding_error) && persisted_count == 1 &&
                std::string(persisted.lifecycle_operation_id) == operation_id,
            "CDP4 durably records the CDL1 operation ID in the command journal");
        auto foreign_binding = persisted;
        foreign_binding.lifecycle_operation_id[0] =
            foreign_binding.lifecycle_operation_id[0] == 'a' ? 'b' : 'a';
        require(!chast::driver_store_detail::validate_lifecycle_binding(foreign_binding, &binding_error),
            "recovery refuses a command whose persisted operation ID names another lifecycle");
        CloseHandle(lifecycle_command.value); lifecycle_command.value = nullptr;
        require(chast::recover_display_driver_store(chast::display_driver_pending_path(), &error),
            "unlaunched stop helper intent is reconciled while preserving the parent lifecycle");
        CloseHandle(file.value); file.value = nullptr;
        chast::DisplayDriverLifecycleAcknowledgment decision;
        require(chast::recover_display_driver_lifecycle_store(path, &error, true,
            [&] { return baseline; }, &decision) && chast::display_driver_disk_idle(),
            "an unlaunched stop is retired only through the explicit audited recovery path");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_lifecycle_pending_path();
        const auto baseline = driver_probe(chast::DisplayDriverAction::Stop, false);
        const auto stopped = driver_probe(chast::DisplayDriverAction::Stop, true);
        const auto removed = driver_probe(chast::DisplayDriverAction::Remove, true);
        std::string error;
        Handle file;
        file.value = chast::create_display_driver_lifecycle_store(path,
            chast::new_display_driver_lifecycle_id(&error), baseline, &error);
        require(file.value != INVALID_HANDLE_VALUE, "create successful uninstall lifecycle fixture");
        require(chast::append_display_driver_lifecycle_store(file.value,
            chast::DisplayDriverLifecyclePhase::StopConfirmed, stopped, &error),
            "stop confirmation permits monitor removal while retaining the same adapter and service");
        auto invalid_stopped = stopped;
        invalid_stopped.monitor_instances = {L"monitor\\external"};
        invalid_stopped.active_monitors = 1;
        require(!chast::append_display_driver_lifecycle_store(file.value,
            chast::DisplayDriverLifecyclePhase::RemoveIntent, invalid_stopped, &error),
            "remove intent rejects a changed or still-active post-stop inventory");
        require(chast::append_display_driver_lifecycle_store(file.value,
            chast::DisplayDriverLifecyclePhase::RemoveIntent, stopped, &error) &&
            chast::append_display_driver_lifecycle_store(file.value,
                chast::DisplayDriverLifecyclePhase::RemoveConfirmed, removed, &error),
            "remove intent and confirmed absence form the only successful terminal sequence");
        require(chast::retire_display_driver_lifecycle_store(file.value, &error) &&
            chast::display_driver_disk_idle(),
            "completed lifecycle retires to an audit result and releases the transaction block");
        CloseHandle(file.value); file.value = nullptr;
        chast::DisplayDriverLifecycleState saved;
        Handle last;
        last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | READ_CONTROL,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        require(last.value != INVALID_HANDLE_VALUE &&
            chast::load_display_driver_lifecycle_store(last.value, saved, &error) &&
            saved.phase == chast::DisplayDriverLifecyclePhase::RemoveConfirmed,
            "retired uninstall lifecycle retains its terminal inventory");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_lifecycle_pending_path();
        const auto baseline = driver_probe(chast::DisplayDriverAction::Stop, false);
        const auto stopped = driver_probe(chast::DisplayDriverAction::Stop, true);
        std::string error;
        Handle file;
        file.value = chast::create_display_driver_lifecycle_store(path,
            chast::new_display_driver_lifecycle_id(&error), baseline, &error);
        require(file.value != INVALID_HANDLE_VALUE, "create crash-recovery lifecycle fixture");
        CloseHandle(file.value); file.value = nullptr;
        unsigned scans = 0, stop_checks = 0;
        const auto read = [&] { ++scans; return stopped; };
        require(!chast::recover_display_driver_lifecycle_store(path, &error, false, read, nullptr,
                [&](const auto& instances, std::string*) {
                    ++stop_checks;
                    require(scans == 1 && instances == baseline.adapter_instances,
                        "late stop confirms devnode state between complete original-identity scans");
                    return true;
                }) && scans == 2 && stop_checks == 1 && !chast::display_driver_disk_idle(),
            "recovery records a stable independently confirmed stop but never continues with remove automatically");
        chast::DisplayDriverLifecycleState recovered;
        {
            Handle pending;
            pending.value = CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL,
                FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            require(pending.value != INVALID_HANDLE_VALUE &&
                chast::load_display_driver_lifecycle_store(pending.value, recovered, &error) &&
                recovered.phase == chast::DisplayDriverLifecyclePhase::StopConfirmed,
                "late stop observation is persisted as an intermediate lifecycle phase");
        }
        chast::DisplayDriverLifecycleAcknowledgment decision;
        require(chast::recover_display_driver_lifecycle_store(path, &error, true, read, &decision) &&
            scans == 4 && chast::display_driver_disk_idle() && decision.decision_id.size() == 32 &&
            decision.actor_sid.starts_with("S-") && decision.acknowledged_at.size() == 20,
            "explicit abandonment requires fresh stable scans and records administrator identity");
        Handle last;
        last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | READ_CONTROL,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        require(last.value != INVALID_HANDLE_VALUE &&
            chast::load_display_driver_lifecycle_store(last.value, recovered, &error) &&
            recovered.phase == chast::DisplayDriverLifecyclePhase::Abandoned && recovered.has_acknowledgment &&
            recovered.acknowledgment.decision_id == decision.decision_id,
            "abandoned partial uninstall remains auditable after lifecycle retirement");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_lifecycle_pending_path();
        const auto baseline = driver_probe(chast::DisplayDriverAction::Stop, false);
        std::string error;
        Handle file;
        file.value = chast::create_display_driver_lifecycle_store(path,
            chast::new_display_driver_lifecycle_id(&error), baseline, &error);
        require(file.value != INVALID_HANDLE_VALUE, "create incomplete-scan lifecycle fixture");
        CloseHandle(file.value); file.value = nullptr;
        unsigned scans = 0;
        const auto bad_scan = [&] {
            ++scans;
            auto probe = baseline;
            probe.scan_error = "injected incomplete device scan";
            return probe;
        };
        require(!chast::recover_display_driver_lifecycle_store(path, &error, true, bad_scan) && scans == 2 &&
            !chast::display_driver_disk_idle(),
            "even explicit recovery cannot discard an incomplete or unstable device inventory");
    }
    for (const std::string scenario : {"running", "status-unavailable", "change-after-status",
             "scan-fails-after-status", "incomplete-first", "foreign-identity",
             "headless-running", "outputs-still-present"}) {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_lifecycle_pending_path();
        const auto zero_outputs = driver_probe(chast::DisplayDriverAction::Stop, true);
        const auto baseline = scenario == "headless-running" ? zero_outputs :
            driver_probe(chast::DisplayDriverAction::Stop, false);
        std::string error;
        Handle file;
        file.value = chast::create_display_driver_lifecycle_store(path,
            chast::new_display_driver_lifecycle_id(&error), baseline, &error);
        require(file.value != INVALID_HANDLE_VALUE, "create stop-evidence refusal fixture");
        LARGE_INTEGER initial_size{};
        require(GetFileSizeEx(file.value, &initial_size), "measure initial stop-intent record");
        CloseHandle(file.value); file.value = nullptr;
        unsigned scans = 0, stop_checks = 0;
        const auto read = [&] {
            ++scans;
            auto observed = scenario == "outputs-still-present" ? baseline : zero_outputs;
            if (scenario == "foreign-identity" || (scenario == "change-after-status" && scans == 2))
                observed.adapter_instances = {L"root\\usbmmidd\\replacement"};
            if ((scenario == "incomplete-first" && scans == 1) ||
                (scenario == "scan-fails-after-status" && scans == 2))
                observed.scan_error = "injected incomplete scan";
            return observed;
        };
        const auto stopped = [&](const std::vector<std::wstring>& instances, std::string* detail) {
            ++stop_checks;
            require(scans == 1 && instances == baseline.adapter_instances,
                "stop-state query is bracketed by inventories of the original adapter identities");
            if (scenario == "change-after-status" || scenario == "scan-fails-after-status") return true;
            if (detail) *detail = scenario == "status-unavailable"
                ? "injected devnode query failure" : "virtual display adapter is still started";
            return false;
        };
        require(!chast::recover_display_driver_lifecycle_store(path, &error, false, read, nullptr, stopped) &&
                !error.empty() && scans == 2 && !chast::display_driver_disk_idle(),
            "unproved adapter stop retains pending after two inventory observations");
        const bool invalid_candidate = scenario == "incomplete-first" ||
            scenario == "foreign-identity" || scenario == "outputs-still-present";
        require(stop_checks == (invalid_candidate ? 0u : 1u),
            "only a complete inactive inventory of the original adapters can request stop-state confirmation");
        Handle pending;
        pending.value = CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        chast::DisplayDriverLifecycleState recovered;
        LARGE_INTEGER pending_size{};
        require(pending.value != INVALID_HANDLE_VALUE &&
                chast::load_display_driver_lifecycle_store(pending.value, recovered, &error) &&
                recovered.phase == chast::DisplayDriverLifecyclePhase::StopIntent &&
                GetFileSizeEx(pending.value, &pending_size) && pending_size.QuadPart == initial_size.QuadPart,
            "zero outputs, unreadable status or concurrent changes never persist a false StopConfirmed frame");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_lifecycle_pending_path();
        const auto baseline = driver_probe(chast::DisplayDriverAction::Stop, true);
        std::string error;
        Handle file;
        file.value = chast::create_display_driver_lifecycle_store(path,
            chast::new_display_driver_lifecycle_id(&error), baseline, &error);
        require(file.value != INVALID_HANDLE_VALUE, "create headless running-adapter acknowledgment fixture");
        LARGE_INTEGER initial_size{};
        require(GetFileSizeEx(file.value, &initial_size), "measure initial headless stop-intent record");
        CloseHandle(file.value); file.value = nullptr;
        unsigned scans = 0, stop_checks = 0;
        chast::DisplayDriverLifecycleAcknowledgment decision;
        require(chast::recover_display_driver_lifecycle_store(path, &error, true,
                [&] { ++scans; return baseline; }, &decision,
                [&](const auto& instances, std::string*) {
                    ++stop_checks;
                    require(scans == 1 && instances == baseline.adapter_instances,
                        "explicit review still checks stop state between the same original inventories");
                    return false;
                }) && scans == 2 && stop_checks == 1 && chast::display_driver_disk_idle(),
            "explicit audited abandonment may accept a stable running adapter without claiming it was stopped");
        Handle last;
        last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | READ_CONTROL,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        chast::DisplayDriverLifecycleState recovered;
        LARGE_INTEGER final_size{};
        require(last.value != INVALID_HANDLE_VALUE &&
                chast::load_display_driver_lifecycle_store(last.value, recovered, &error) &&
                recovered.phase == chast::DisplayDriverLifecyclePhase::Abandoned && recovered.has_acknowledgment &&
                recovered.acknowledgment.decision_id == decision.decision_id &&
                GetFileSizeEx(last.value, &final_size) && final_size.QuadPart == 2 * initial_size.QuadPart,
            "headless abandonment records only StopIntent and its audit decision, with no invented stop confirmation");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_lifecycle_pending_path();
        const auto baseline = driver_probe(chast::DisplayDriverAction::Stop, false);
        std::string error;
        deny_store_hardening = true;
        const auto file = chast::create_display_driver_lifecycle_store(path, std::string(32, 'a'), baseline, &error);
        deny_store_hardening = false;
        WIN32_FIND_DATAW entry{};
        const auto pattern = dir.root + L"\\chast\\.chast-stage-*";
        HANDLE search = FindFirstFileW(pattern.c_str(), &entry);
        const bool no_staging_file = search == INVALID_HANDLE_VALUE;
        if (search != INVALID_HANDLE_VALUE) FindClose(search);
        require(file == INVALID_HANDLE_VALUE && no_staging_file &&
            GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES && chast::display_driver_disk_idle(),
            "lifecycle hardening failure never publishes a partial pending journal");
    }
    std::printf("uninstall lifecycle journal scenarios: %u/%u PASS\n", index, index);
}
chast::DisplayUninstallTopology uninstall_desktop_fixture() {
    chast::DisplayUninstallTopology result;
    result.desktop = {"S-1-5-21-1-2-3-1001", 2, 12345};
    result.desktop.boot_id = 73; result.desktop.has_boot_id = true;
    for (UINT i = 0; i != 2; ++i) {
        DISPLAYCONFIG_MODE_INFO source{}, target{};
        source.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE; source.id = i; source.adapterId = {9, 0};
        source.sourceMode = {1920, 1080, DISPLAYCONFIG_PIXELFORMAT_32BPP, {static_cast<LONG>(1920 * i), 0}};
        target.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET; target.id = 10 + i; target.adapterId = {9, 0};
        auto& signal = target.targetMode.targetVideoSignalInfo;
        signal.pixelRate = 148500000; signal.hSyncFreq = {67500, 1}; signal.vSyncFreq = {60, 1};
        signal.activeSize = {1920, 1080}; signal.totalSize = {2200, 1125};
        signal.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
        DISPLAYCONFIG_PATH_INFO path{};
        path.flags = DISPLAYCONFIG_PATH_ACTIVE;
        path.sourceInfo.adapterId = source.adapterId; path.sourceInfo.id = source.id; path.sourceInfo.modeInfoIdx = 2 * i;
        path.targetInfo.adapterId = target.adapterId; path.targetInfo.id = target.id; path.targetInfo.modeInfoIdx = 2 * i + 1;
        path.targetInfo.outputTechnology = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
        path.targetInfo.rotation = DISPLAYCONFIG_ROTATION_IDENTITY; path.targetInfo.scaling = DISPLAYCONFIG_SCALING_IDENTITY;
        path.targetInfo.refreshRate = {60, 1}; path.targetInfo.targetAvailable = TRUE;
        path.targetInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
        result.layout.paths.push_back(path); result.layout.modes.push_back(source); result.layout.modes.push_back(target);
        result.interfaces.push_back(i ? L"\\\\?\\display#virtual" : L"\\\\?\\display#physical");
        result.instances.push_back(i ? L"monitor\\old" : L"monitor\\physical");
    }
    return result;
}
chast::DisplayUninstallTopology select_uninstall_outputs(const chast::DisplayUninstallTopology& original,
    const std::vector<size_t>& selected) {
    chast::DisplayUninstallTopology result;
    result.desktop = original.desktop;
    for (const auto index : selected) {
        auto path = original.layout.paths[index];
        const auto source = original.layout.modes[path.sourceInfo.modeInfoIdx];
        const auto target = original.layout.modes[path.targetInfo.modeInfoIdx];
        path.sourceInfo.modeInfoIdx = static_cast<UINT>(result.layout.modes.size());
        result.layout.modes.push_back(source);
        path.targetInfo.modeInfoIdx = static_cast<UINT>(result.layout.modes.size());
        result.layout.modes.push_back(target);
        result.layout.paths.push_back(path);
        result.interfaces.push_back(original.interfaces[index]); result.instances.push_back(original.instances[index]);
    }
    return result;
}
void uninstall_desktop_tests() {
    {
        Handle token; token.value = nullptr;
        require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &token.value) != FALSE,
            "open the current process token for UAC identity normalization");
        DWORD bytes = 0;
        TOKEN_ELEVATION_TYPE elevation{};
        require(GetTokenInformation(token.value, TokenElevationType, &elevation, sizeof(elevation), &bytes) != FALSE,
            "read the current token elevation type");
        chast::DisplayUninstallDesktopContext current;
        std::string error;
        require(chast::display_uninstall_topology_detail::read_token_context(token.value, current, &error),
            "read the current token's normalized interactive identity");
        Handle restricted;
        require(CreateRestrictedToken(token.value, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0, nullptr,
                &restricted.value) != FALSE,
            "derive the same kind of restricted token used by the tray host");
        chast::DisplayUninstallDesktopContext restricted_context;
        require(chast::display_uninstall_topology_detail::read_token_context(restricted.value, restricted_context, &error) &&
            current.owner_sid == restricted_context.owner_sid && current.session_id == restricted_context.session_id &&
            current.authentication_id == restricted_context.authentication_id,
            "a restricted tray-host token and its elevated recovery token resolve to one logon identity");
        if (elevation == TokenElevationTypeFull || elevation == TokenElevationTypeLimited) {
            TOKEN_LINKED_TOKEN linked_info{};
            require(GetTokenInformation(token.value, TokenLinkedToken, &linked_info, sizeof(linked_info), &bytes) != FALSE &&
                linked_info.LinkedToken != nullptr, "obtain the matching UAC linked token");
            Handle linked; linked.value = linked_info.LinkedToken;
            TOKEN_ELEVATION_TYPE linked_elevation{};
            require(GetTokenInformation(linked.value, TokenElevationType, &linked_elevation, sizeof(linked_elevation), &bytes) != FALSE &&
                linked_elevation != elevation, "linked tokens have opposite UAC elevation types");
            chast::DisplayUninstallDesktopContext paired;
            require(chast::display_uninstall_topology_detail::read_token_context(linked.value, paired, &error) &&
                current.owner_sid == paired.owner_sid && current.session_id == paired.session_id &&
                current.authentication_id == paired.authentication_id,
                "UAC full and filtered tokens normalize to one user, session and authentication identity");
        } else {
            require(elevation == TokenElevationTypeDefault,
                "tokens outside the UAC full/limited pair use the default elevation type");
        }
    }
    const auto desktop = uninstall_desktop_fixture();
    unsigned count = 0;
    for (const std::string scenario : {"valid", "headless", "query-failed", "identity-failed", "context-failed",
             "login-changed", "missing-mode", "duplicate-instance", "duplicate-target", "empty-identity",
             "overlong-identity", "invalid-owner", "missing-login", "too-many-targets", "boot-changed", "boot-missing"}) {
        unsigned queries = 0, identities = 0, contexts = 0;
        std::vector<uint8_t> bytes{1, 2, 3};
        std::string error;
        const bool captured = chast::capture_display_uninstall_topology(bytes, &error,
            [&](auto& layout, std::string*) {
                ++queries; layout = desktop.layout;
                if (scenario == "headless") layout = {};
                if (scenario == "missing-mode") layout.modes.pop_back();
                if (scenario == "duplicate-target") layout.paths[1] = layout.paths[0];
                if (scenario == "too-many-targets") layout.paths.resize(65);
                return scenario != "query-failed";
            },
            [&](const auto&, std::wstring& interface_path, std::wstring& instance, std::string*) {
                const auto i = identities++;
                interface_path = desktop.interfaces[i]; instance = desktop.instances[i];
                if (scenario == "duplicate-instance") instance = desktop.instances[0];
                if (scenario == "empty-identity") instance.clear();
                if (scenario == "overlong-identity") interface_path.assign(128, L'x');
                return scenario != "identity-failed" || i != 1;
            },
            [&](auto& context, std::string*) {
                ++contexts; context = desktop.desktop;
                if (scenario == "login-changed" && contexts == 2) ++context.authentication_id;
                if (scenario == "invalid-owner") context.owner_sid = "not-a-sid";
                if (scenario == "missing-login") context.authentication_id = 0;
                if (scenario == "boot-changed" && contexts == 2) ++context.boot_id;
                if (scenario == "boot-missing") { context.boot_id = 0; context.has_boot_id = false; }
                return scenario != "context-failed";
            });
        require(captured == (scenario == "valid" || scenario == "headless"),
            "uninstall desktop capture accepts only complete identity-bound layout observations");
        if (captured) {
            chast::DisplayUninstallTopology decoded;
            std::vector<uint8_t> encoded;
            require(queries == 1 && contexts == 2 &&
                chast::decode_display_uninstall_topology(bytes, decoded, &error) &&
                decoded.desktop == desktop.desktop &&
                decoded.layout.paths.size() == (scenario == "headless" ? 0 : 2) &&
                (scenario == "headless" || decoded.instances == desktop.instances) &&
                chast::encode_display_uninstall_topology(decoded, encoded, &error) && encoded == bytes,
                "desktop roundtrip preserves physical and virtual output identities, modes and login context");
            auto bad = bytes; bad.push_back(0);
            require(!chast::decode_display_uninstall_topology(bad, decoded, &error) && decoded.instances.empty(),
                "a trailing or malformed desktop snapshot publishes no partial layout");
            bad = bytes; bad[0] ^= 1;
            require(!chast::decode_display_uninstall_topology(bad, decoded, &error), "unknown desktop snapshot versions are rejected");
            bad = bytes; bad.back() = 1;
            require(!chast::decode_display_uninstall_topology(bad, decoded, &error),
                "nonzero unused desktop storage is not accepted as a canonical snapshot");
            if (scenario == "valid") {
                auto polluted = desktop;
                const auto source = polluted.layout.modes[0].sourceMode;
                std::memset(&polluted.layout.modes[0].targetMode, 0x7f,
                    sizeof(polluted.layout.modes[0].targetMode));
                polluted.layout.modes[0].sourceMode = source;
                require(chast::encode_display_uninstall_topology(polluted, encoded, &error) && encoded == bytes,
                    "unused CCD union bytes cannot leak into or destabilize a persistent snapshot");
                polluted = desktop; ++polluted.desktop.authentication_id;
                require(chast::encode_display_uninstall_topology(polluted, encoded, &error) &&
                    !chast::same_display_uninstall_topology(bytes, encoded),
                    "a different login identity cannot compare equal to the original desktop");
            }
        } else require(bytes.empty(), "failed desktop capture discards every partial output");
        ++count;
    }
    std::printf("uninstall desktop snapshot scenarios: %u/%u PASS\n", count, count);
    count = 0;
    using Desktop = chast::DisplayUninstallDesktopCheck;
    for (const std::string scenario : {"unchanged", "reordered", "reordered-modes", "equivalent-rates", "virtual-missing", "physical-missing",
             "headless-unchanged", "headless-unexpected", "headless-virtual-missing", "all-missing",
             "owner-changed", "session-changed", "login-changed", "physical-moved", "virtual-moved",
             "source-changed", "target-changed", "adapter-changed", "interface-changed", "instance-changed",
             "resolution-changed", "refresh-changed", "rotation-changed", "timing-changed", "new-output",
             "missing-baseline", "corrupt-current", "invalid-virtual-inventory", "boot-changed", "boot-missing"}) {
        auto original = desktop, observed = desktop;
        std::vector<std::wstring> virtual_instances = {L"monitor\\old"};
        Desktop wanted = Desktop::LayoutChanged;
        if (scenario == "unchanged") wanted = Desktop::MatchesOriginal;
        if (scenario == "reordered") { observed = select_uninstall_outputs(original, {1, 0}); wanted = Desktop::LayoutChanged; }
        if (scenario == "reordered-modes") {
            std::reverse(observed.layout.modes.begin(), observed.layout.modes.end());
            for (auto& path : observed.layout.paths) {
                path.sourceInfo.modeInfoIdx = static_cast<UINT>(observed.layout.modes.size() - 1 - path.sourceInfo.modeInfoIdx);
                path.targetInfo.modeInfoIdx = static_cast<UINT>(observed.layout.modes.size() - 1 - path.targetInfo.modeInfoIdx);
            }
            wanted = Desktop::MatchesOriginal;
        }
        if (scenario == "equivalent-rates") {
            observed.layout.paths[0].targetInfo.refreshRate = {120, 2};
            observed.layout.modes[1].targetMode.targetVideoSignalInfo.vSyncFreq = {120, 2};
            wanted = Desktop::MatchesOriginal;
        }
        if (scenario == "virtual-missing") { observed = select_uninstall_outputs(original, {0}); wanted = Desktop::OriginalVirtualOutputsMissing; }
        if (scenario == "physical-missing") observed = select_uninstall_outputs(original, {1});
        if (scenario == "all-missing") observed = select_uninstall_outputs(original, {});
        if (scenario == "headless-unchanged") {
            original = observed = select_uninstall_outputs(original, {}); wanted = Desktop::MatchesOriginal;
        }
        if (scenario == "headless-unexpected") original = select_uninstall_outputs(original, {});
        if (scenario == "headless-virtual-missing") {
            original = select_uninstall_outputs(original, {1}); observed = select_uninstall_outputs(original, {});
            wanted = Desktop::OriginalVirtualOutputsMissing;
        }
        if (scenario == "owner-changed") { observed.desktop.owner_sid = "S-1-5-21-1-2-3-1002"; wanted = Desktop::ContextChanged; }
        if (scenario == "session-changed") { ++observed.desktop.session_id; wanted = Desktop::ContextChanged; }
        if (scenario == "login-changed") { ++observed.desktop.authentication_id; wanted = Desktop::ContextChanged; }
        if (scenario == "boot-changed") { ++observed.desktop.boot_id; wanted = Desktop::ContextChanged; }
        if (scenario == "boot-missing") {
            observed.desktop.boot_id = 0; observed.desktop.has_boot_id = false; wanted = Desktop::EvidenceMissing;
        }
        if (scenario == "physical-moved") ++observed.layout.modes[0].sourceMode.position.x;
        if (scenario == "virtual-moved") ++observed.layout.modes[2].sourceMode.position.x;
        if (scenario == "source-changed") { ++observed.layout.paths[0].sourceInfo.id; ++observed.layout.modes[0].id; }
        if (scenario == "target-changed") { ++observed.layout.paths[1].targetInfo.id; ++observed.layout.modes[3].id; }
        if (scenario == "adapter-changed") {
            ++observed.layout.paths[0].targetInfo.adapterId.LowPart; ++observed.layout.modes[1].adapterId.LowPart;
        }
        if (scenario == "interface-changed") observed.interfaces[0] += L"replacement";
        if (scenario == "instance-changed") observed.instances[0] += L"replacement";
        if (scenario == "resolution-changed") observed.layout.modes[0].sourceMode.width = 1280;
        if (scenario == "refresh-changed") observed.layout.paths[0].targetInfo.refreshRate = {75, 1};
        if (scenario == "rotation-changed") observed.layout.paths[0].targetInfo.rotation = DISPLAYCONFIG_ROTATION_ROTATE90;
        if (scenario == "timing-changed") ++observed.layout.modes[1].targetMode.targetVideoSignalInfo.totalSize.cx;
        if (scenario == "new-output") original = select_uninstall_outputs(original, {0});
        std::vector<uint8_t> before, now;
        require(chast::encode_display_uninstall_topology(original, before, nullptr) &&
            chast::encode_display_uninstall_topology(observed, now, nullptr), "prepare well-formed desktop comparison evidence");
        if (scenario == "missing-baseline") { before.clear(); wanted = Desktop::EvidenceMissing; }
        if (scenario == "corrupt-current") { now[0] ^= 1; wanted = Desktop::EvidenceMissing; }
        if (scenario == "invalid-virtual-inventory") { virtual_instances.push_back(virtual_instances[0]); wanted = Desktop::EvidenceMissing; }
        const auto assessment = chast::assess_display_uninstall_desktop(before, now, virtual_instances);
        require(assessment.classification == wanted &&
            assessment.missing_original_virtual_outputs == (wanted == Desktop::OriginalVirtualOutputsMissing
                ? std::vector<std::wstring>{L"monitor\\old"} : std::vector<std::wstring>{}),
            "desktop preflight distinguishes missing owned outputs from login or external layout changes");
        require(std::string(chast::display_uninstall_desktop_check_name(wanted)) != "unknown",
            "desktop preflight categories have readable stable diagnostic names");
        ++count;
    }
    std::printf("uninstall desktop comparison scenarios: %u/%u PASS\n", count, count);
    {
        auto legacy = desktop;
        legacy.desktop.boot_id = 0; legacy.desktop.has_boot_id = false;
        std::vector<uint8_t> bytes, encoded, modern;
        chast::DisplayUninstallTopology decoded;
        require(chast::encode_display_uninstall_topology(legacy, bytes, nullptr) &&
            chast::decode_display_uninstall_topology(bytes, decoded, nullptr) && !decoded.desktop.has_boot_id &&
            chast::encode_display_uninstall_topology(decoded, encoded, nullptr) && bytes == encoded &&
            chast::encode_display_uninstall_topology(desktop, modern, nullptr) && modern.size() == bytes.size() + 8,
            "legacy CUT1 roundtrips unchanged without assigning current boot evidence");
        UINT legacy_magic = 0, modern_magic = 0;
        std::memcpy(&legacy_magic, bytes.data(), sizeof(legacy_magic));
        std::memcpy(&modern_magic, modern.data(), sizeof(modern_magic));
        require(legacy_magic == 0x43555431 && modern_magic == 0x43555432,
            "boot-bound CUT2 and original CUT1 use distinct version headers");
        auto invalid = modern; std::memcpy(invalid.data(), &legacy_magic, sizeof(legacy_magic));
        require(!chast::decode_display_uninstall_topology(invalid, decoded, nullptr), "a new-sized payload cannot masquerade as CUT1");
        invalid = bytes; std::memcpy(invalid.data(), &modern_magic, sizeof(modern_magic));
        require(!chast::decode_display_uninstall_topology(invalid, decoded, nullptr), "CUT2 cannot omit its boot fields");
        legacy.desktop.boot_id = 1;
        require(!chast::encode_display_uninstall_topology(legacy, invalid, nullptr), "unknown boot evidence cannot contain an untagged counter");
        legacy.desktop.boot_id = 0; legacy.desktop.has_boot_id = true;
        require(chast::encode_display_uninstall_topology(legacy, modern, nullptr) &&
            chast::decode_display_uninstall_topology(modern, decoded, nullptr) && decoded.desktop.has_boot_id && !decoded.desktop.boot_id,
            "a known zero boot counter remains distinct from a legacy missing counter");
        auto paired = desktop;
        paired.desktop.paired_authentication_id = 54321;
        std::vector<uint8_t> cut3;
        chast::DisplayUninstallTopology decoded_pair;
        require(chast::encode_display_uninstall_topology(paired, cut3, nullptr) &&
            chast::decode_display_uninstall_topology(cut3, decoded_pair, nullptr) &&
            decoded_pair.desktop.authentication_id == desktop.desktop.authentication_id &&
            decoded_pair.desktop.paired_authentication_id == paired.desktop.paired_authentication_id &&
            decoded_pair.desktop == paired.desktop,
            "CUT3 preserves both members of the verified linked-token identity pair");
        auto legacy_full_token = desktop;
        legacy_full_token.desktop.authentication_id = paired.desktop.paired_authentication_id;
        std::vector<uint8_t> cut2_full;
        require(chast::encode_display_uninstall_topology(legacy_full_token, cut2_full, nullptr) &&
            chast::assess_display_uninstall_desktop(cut2_full, cut3, {L"monitor\\old"}).classification ==
                chast::DisplayUninstallDesktopCheck::MatchesOriginal,
            "a pre-upgrade CUT2 baseline written by the linked full token matches the verified CUT3 pair");
    }
}
struct CompensationFixture {
    StoreDirectory directory;
    Handle lifecycle, compensation;
    std::string error, operation;
    chast::VirtualDisplayProbe inventory, stopped;
    chast::DisplayDriverRestoreBaseline baseline;
    chast::DisplayDriverCompensationObservation observed;
    CompensationFixture(unsigned index, const std::string& variant = {}) : directory(index) {
        compensation_context_reader = {};
        using Action = chast::DisplayDriverAction;
        inventory = driver_probe(Action::Stop, false);
        inventory.adapter_instances.push_back(L"root\\usbmmidd\\test2");
        inventory.adapter_instances.push_back(L"root\\usbmmidd\\test3");
        if (variant == "display-instance") inventory.adapter_instances[0] = L"root\\display\\0000";
        if (variant == "sixteen") {
            inventory.adapter_instances.clear();
            for (unsigned i = 0; i != 16; ++i)
                inventory.adapter_instances.push_back(L"root\\usbmmidd\\test" + std::to_wstring(100 + i));
        }
        stopped = inventory; stopped.monitor_instances.clear(); stopped.active_monitors = 0;
        observed.inventory = stopped;
        for (size_t i = 0; i < inventory.adapter_instances.size(); ++i) {
            baseline.adapters.push_back({inventory.adapter_instances[i],
                variant == "all-stopped" || (variant != "sixteen" && i == 1) ? 0u : DN_STARTED, 0});
            observed.runtime.push_back({inventory.adapter_instances[i], 0, 0});
        }
        observed.ownership.package_version = "test-package";
        observed.ownership.package_sha256 = std::string(64, 'a');
        observed.ownership.transaction_id = std::string(32, 'b');
        observed.ownership.installed_at = "2026-11-29T00:00:00Z";
        observed.verified_package_sha256 = observed.ownership.package_sha256;
        baseline.package_sha256 = observed.verified_package_sha256;
        baseline.ownership_json = chast::virtual_display_install_json(observed.ownership);
        auto desktop = uninstall_desktop_fixture();
        if (variant == "layout" || variant == "layout-headless") {
            desktop.layout.paths[1].sourceInfo.adapterId = desktop.layout.paths[1].targetInfo.adapterId = {10, 0};
            desktop.layout.modes[2].adapterId = desktop.layout.modes[3].adapterId = {10, 0};
            if (variant == "layout-headless") { desktop.layout = {}; desktop.interfaces.clear(); desktop.instances.clear(); }
        }
        chast::DisplayDriverLifecycleAcknowledgment actor;
        require(chast::make_ack(actor, &error), "read the test actor without requesting elevation");
        desktop.desktop.owner_sid = variant == "foreign-owner" ? "S-1-5-21-9-8-7-1001" : actor.actor_sid;
        if (variant == "legacy-context") { desktop.desktop.boot_id = 0; desktop.desktop.has_boot_id = false; }
        compensation_live_context = desktop.desktop;
        require(chast::encode_display_uninstall_topology(desktop, baseline.topology, &error) &&
            chast::encode_display_uninstall_topology(select_uninstall_outputs(desktop, variant == "layout-headless" ? std::vector<size_t>{} : std::vector<size_t>{0}), observed.topology, &error),
            "prepare original and stopped compensation desktops");
        if (variant == "no-topology") baseline.topology.clear();
        operation = chast::new_display_driver_lifecycle_id(&error);
        lifecycle.value = chast::create_display_driver_lifecycle_store(chast::display_driver_lifecycle_pending_path(),
            operation, inventory, &error, &baseline);
        require(lifecycle.value != INVALID_HANDLE_VALUE, "create isolated compensation source lifecycle");
        if (variant != "stop-intent") require(chast::append_display_driver_lifecycle_store(lifecycle.value,
            chast::DisplayDriverLifecyclePhase::StopConfirmed, stopped, &error), "confirm the fixture stop");
    }
    ~CompensationFixture() { compensation_context_reader = {}; }
    bool authorize(const std::string& requested) {
        compensation.value = chast::authorize_display_driver_compensation_store(lifecycle.value, requested, observed, &error);
        return compensation.value != INVALID_HANDLE_VALUE;
    }
    bool step(chast::DisplayDriverCompensationPhase phase, uint32_t adapter = UINT32_MAX) {
        const chast::DisplayAdapterExecutionResult execution{true, true, 0, true,
            {chast::DisplayAdapterRestoreSubmission::Submitted, ERROR_SUCCESS, true, false}};
        const chast::DisplayDesktopExecutionResult desktop_execution{true, true, 0, true,
            {chast::DisplayLayoutRestoreSubmission::AlreadyRestored, ERROR_SUCCESS}};
        return chast::append_display_driver_compensation_store(compensation.value, lifecycle.value, phase, adapter, observed, &error,
            phase == chast::DisplayDriverCompensationPhase::AdapterDrained ? &execution : nullptr,
            phase == chast::DisplayDriverCompensationPhase::OutputsDrained || phase == chast::DisplayDriverCompensationPhase::LayoutDrained ? &desktop_execution : nullptr);
    }
};
struct CompensationPreparationFixture {
    CompensationFixture source;
    std::wstring old_local, local_root;
    explicit CompensationPreparationFixture(unsigned index, const std::string& variant = {}) : source(index, variant) {
        wchar_t old[32768]{}; const auto size = GetEnvironmentVariableW(L"LOCALAPPDATA", old, 32768);
        if (size && size < 32768) old_local.assign(old, size);
        // Keep per-user ACL updates separate from machine-state fixtures, as
        // they are in production. Sharing Chast/chast would alter the mocked
        // machine journals' inherited permissions on case-insensitive Windows.
        local_root = source.directory.root + L"\\user-local";
        require(CreateDirectoryW(local_root.c_str(), nullptr) &&
            CreateDirectoryW((local_root + L"\\Chast").c_str(), nullptr),
            "isolate per-user recovery storage from machine-state fixture ACLs");
        SetEnvironmentVariableW(L"LOCALAPPDATA", local_root.c_str());
        session_readers = {}; session_readers.observed = source.observed;
        Handle package;
        package.value = CreateFileW(session_package_path().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD written = 0; const char data = 'x';
        require(package.value != INVALID_HANDLE_VALUE && WriteFile(package.value, &data, 1, &written, nullptr) && written == 1,
            "create only the isolated compensation package-lock fixture");
    }
    ~CompensationPreparationFixture() {
        // All paths are fixture-created names under this uniquely owned directory.
        DeleteFileW(chast::display_topology_store_path().c_str());
        DeleteFileW(chast::display_persistent_mode_store_path().c_str());
        RemoveDirectoryW((local_root + L"\\Chast\\DisplayRecovery").c_str());
        RemoveDirectoryW((local_root + L"\\Chast").c_str()); RemoveDirectoryW(local_root.c_str());
        SetEnvironmentVariableW(L"LOCALAPPDATA", old_local.empty() ? nullptr : old_local.c_str());
    }
    void release_source() {
        if (source.compensation.value && source.compensation.value != INVALID_HANDLE_VALUE) {
            CloseHandle(source.compensation.value); source.compensation.value = nullptr;
        }
        if (source.lifecycle.value && source.lifecycle.value != INVALID_HANDLE_VALUE) {
            CloseHandle(source.lifecycle.value); source.lifecycle.value = nullptr;
        }
    }
};
void adapter_restore_tests() {
    using Phase = chast::DisplayDriverCompensationPhase;
    using Submission = chast::DisplayAdapterRestoreSubmission;
    unsigned count = 0;
    for (const std::string scenario : {"valid", "display-instance", "root-hardware", "umdf-service", "operation", "decision", "phase", "sequence", "index", "mask", "actor",
        "original-stopped", "original-problem", "original-restart", "target-started", "empty-instance", "wildcard-instance",
        "not-admin", "boot", "desktop-locked", "revalidate-failed", "late-observation", "late-boot", "owner-change",
        "create", "open", "class", "instance-read", "instance-changed", "instance-tail", "instance-unterminated",
        "devnode-missing", "devnode-changed", "devnode-unterminated", "locate", "replaced",
        "property-read", "hardware", "service", "property-embedded", "property-unterminated", "property-type", "property-oversized", "property-odd",
        "runtime-read", "running", "late-running", "problem", "runtime-restart", "get-params", "existing-reboot", "existing-restart",
        "do-not-configure", "set-params", "set-change", "submit", "submit-reboot", "submit-result-unknown", "result-unknown", "reboot", "restart"}) {
        std::printf("\nadapter restore submission %s\n", scenario.c_str());
        CompensationPreparationFixture f(1200 + ++count, scenario == "display-instance" ? scenario : "");
        require(f.source.authorize(f.source.operation) && f.source.step(Phase::AdapterIntent, 0),
            "persist an isolated authorized exact-adapter intent without executing a device command");
        chast::DisplayDriverLifecycleState original;
        chast::DisplayDriverCompensationState intent;
        require(chast::load_display_driver_lifecycle_store(f.source.lifecycle.value, original, &f.source.error) &&
            chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, intent, &f.source.error),
            "load the original adapter identity and newly recorded intent");
        const auto prior = intent;
        adapter_boundary = {}; adapter_boundary.fault = scenario; adapter_boundary.instance = original.restore_baseline.adapters[0].instance;
        if (scenario == "operation") intent.operation_id[0] = intent.operation_id[0] == 'a' ? 'b' : 'a';
        if (scenario == "decision") intent.authorization.decision_id.clear();
        if (scenario == "phase") intent.phase = Phase::Authorized;
        if (scenario == "sequence") intent.sequence = 1;
        if (scenario == "index") intent.adapter_index = 16;
        if (scenario == "mask") intent.adapter_mask = 0;
        if (scenario == "actor") intent.authorization.actor_sid = "S-1-5-21-9-8-7-1001";
        if (scenario == "original-stopped") original.restore_baseline.adapters[0].status = 0;
        if (scenario == "original-problem") original.restore_baseline.adapters[0].status |= DN_HAS_PROBLEM;
        if (scenario == "original-restart") original.restore_baseline.adapters[0].status |= DN_NEED_RESTART;
        if (scenario == "target-started") intent.observation.runtime[0].status = DN_STARTED;
        if (scenario == "empty-instance") original.restore_baseline.adapters[0].instance = L"root\\usbmmidd\\";
        if (scenario == "wildcard-instance") original.restore_baseline.adapters[0].instance = L"root\\usbmmidd\\*";
        if (scenario == "boot") ++compensation_live_context.boot_id;
        if (scenario == "desktop-locked") session_readers.failure = scenario;
        deny_compensation_administrator = scenario == "not-admin";
        auto result = chast::submit_display_driver_adapter_restore(original, intent, [&](auto& observed, std::string*) {
            ++adapter_boundary.revalidated;
            observed = prior.observation;
            if (scenario == "revalidate-failed") return false;
            if (scenario == "late-observation" && adapter_boundary.revalidated == 2) observed.runtime[2].status = DN_STARTED;
            if (scenario == "late-boot" && adapter_boundary.revalidated == 2) ++compensation_live_context.boot_id;
            if (scenario == "owner-change") observed.ownership.transaction_id = std::string(32, 'f');
            return true;
        }, &f.source.error);
        deny_compensation_administrator = false;
        const auto expected = scenario == "valid" || scenario == "display-instance" || scenario == "root-hardware" ? Submission::Submitted :
            scenario == "submit" || scenario == "submit-reboot" || scenario == "submit-result-unknown" ? Submission::SubmissionFailed :
            scenario == "result-unknown" ? Submission::ResultUnknown : scenario == "reboot" || scenario == "restart" ? Submission::RestartRequired :
            Submission::NotSubmitted;
        require(result.submission == expected && (expected == Submission::Submitted ? f.source.error.empty() : !f.source.error.empty()),
            "adapter submission distinguishes refusal, attempted failure, unknown result and required restart");
        require(adapter_boundary.submitted == (expected == Submission::NotSubmitted ? 0u : 1u) &&
            adapter_boundary.created == adapter_boundary.closed && adapter_boundary.opened <= 1,
            "only one exact adapter may receive one request, all owned handles close and no failure retries");
        if (expected == Submission::SubmissionFailed || expected == Submission::ResultUnknown)
            require(result.system_error != ERROR_SUCCESS, "attempted or unknown outcomes retain the underlying system error");
        require(result.restart_required == (scenario == "reboot" || scenario == "restart" || scenario == "submit-reboot") &&
            result.install_flags_known == (expected != Submission::NotSubmitted && scenario != "result-unknown" && scenario != "submit-result-unknown"),
            "post-attempt restart evidence is retained independently even when the request failed");
        chast::DisplayDriverCompensationState after;
        require(chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, after, &f.source.error) &&
            after.sequence == prior.sequence && after.phase == Phase::AdapterIntent && after.observation.runtime == prior.observation.runtime,
            "API return never manufactures process drain, device effect or compensation completion");
    }
    std::printf("adapter restore submission scenarios: %u/%u PASS\n", count, count);
}
void adapter_restore_effect_tests() {
    using Phase = chast::DisplayDriverCompensationPhase;
    unsigned count = 0;
    for (const std::string scenario : {"valid", "already-observed", "original-output-arrived", "unknown-intent", "wrong-operation",
        "wrong-decision", "wrong-actor", "wrong-index", "wrong-sequence", "wrong-mask", "not-admin", "boot", "desktop-locked",
        "read-failed", "second-read-failed", "still-stopped", "problem", "restart", "other-started", "originally-stopped-started",
        "owner", "package", "incomplete", "replaced", "physical-layout", "output-regressed", "runtime-unstable", "inventory-unstable",
        "boot-after", "desktop-after"}) {
        std::printf("\nadapter restore effect %s\n", scenario.c_str());
        CompensationPreparationFixture f(1300 + ++count);
        require(f.source.authorize(f.source.operation) && f.source.step(Phase::AdapterIntent, 0),
            "create isolated compensation intent before independent drain evidence");
        if (scenario == "already-observed") f.source.observed.runtime[0].status = DN_STARTED;
        if (scenario == "output-regressed") f.source.observed.inventory = f.source.inventory;
        require(f.source.step(Phase::AdapterDrained, 0), "record only simulated independent process drain for effect verification");
        chast::DisplayDriverLifecycleState original;
        chast::DisplayDriverCompensationState drained;
        require(chast::load_display_driver_lifecycle_store(f.source.lifecycle.value, original, &f.source.error) &&
            chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, drained, &f.source.error),
            "load exact original and drained action before checking current effects");
        const auto prior = drained;
        if (scenario == "unknown-intent") drained.phase = Phase::AdapterIntent;
        if (scenario == "wrong-operation") drained.operation_id.clear();
        if (scenario == "wrong-decision") drained.authorization.decision_id.clear();
        if (scenario == "wrong-actor") drained.authorization.actor_sid = "S-1-5-21-9-8-7-1001";
        if (scenario == "wrong-index") drained.adapter_index = 16;
        if (scenario == "wrong-sequence") drained.sequence = 2;
        if (scenario == "wrong-mask") drained.adapter_mask = 0;
        if (scenario == "boot") ++compensation_live_context.boot_id;
        if (scenario == "desktop-locked") session_readers.failure = scenario;
        deny_compensation_administrator = scenario == "not-admin";
        adapter_boundary = {};
        unsigned reads = 0;
        auto accepted = prior.observation;
        const bool verified = chast::observe_display_driver_adapter_restored(original, drained, [&](auto& observed, std::string*) {
            ++reads; observed = prior.observation; observed.runtime[0].status = DN_STARTED;
            if (scenario == "read-failed" || (scenario == "second-read-failed" && reads == 2)) return false;
            if (scenario == "still-stopped" || (scenario == "runtime-unstable" && reads == 2)) observed.runtime[0].status = 0;
            if (scenario == "problem") { observed.runtime[0].status |= DN_HAS_PROBLEM; observed.runtime[0].problem = 10; }
            if (scenario == "restart") observed.runtime[0].status |= DN_NEED_RESTART;
            if (scenario == "other-started") observed.runtime[2].status = DN_STARTED;
            if (scenario == "originally-stopped-started") observed.runtime[1].status = DN_STARTED;
            if (scenario == "owner") observed.ownership.transaction_id = std::string(32, 'f');
            if (scenario == "package") observed.verified_package_sha256 = std::string(64, 'c');
            if (scenario == "incomplete") observed.inventory.scan_error = "injected incomplete scan";
            if (scenario == "replaced") observed.inventory.adapter_instances[0] = L"root\\usbmmidd\\foreign";
            if (scenario == "physical-layout") {
                chast::DisplayUninstallTopology changed;
                require(chast::decode_display_uninstall_topology(observed.topology, changed, &f.source.error), "decode only the simulated current desktop");
                ++changed.layout.modes[0].sourceMode.position.x;
                require(chast::encode_display_uninstall_topology(changed, observed.topology, &f.source.error), "change only the simulated physical layout");
            }
            if (scenario == "output-regressed") observed.inventory = f.source.stopped;
            if (scenario == "original-output-arrived" || (scenario == "inventory-unstable" && reads == 2)) {
                observed.inventory = f.source.inventory; observed.topology = original.restore_baseline.topology;
            }
            if (scenario == "boot-after" && reads == 2) ++compensation_live_context.boot_id;
            if (scenario == "desktop-after" && reads == 2) session_readers.failure = "desktop-locked";
            return true;
        }, accepted, &f.source.error);
        deny_compensation_administrator = false;
        const bool expected = scenario == "valid" || scenario == "already-observed" || scenario == "original-output-arrived";
        require(verified == expected && (verified ? f.source.error.empty() && reads == 2 && (accepted.runtime[0].status & DN_STARTED) :
            !f.source.error.empty() && accepted.runtime.empty() && accepted.topology.empty()),
            "only stable exact adapter effects produce a fresh accepted observation; failures clear stale evidence");
        require(!adapter_boundary.created && !adapter_boundary.submitted, "effect verification never invokes a device installer or replays an intent");
        chast::DisplayDriverCompensationState after;
        require(chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, after, &f.source.error) &&
            after.sequence == prior.sequence && after.phase == Phase::AdapterDrained && after.observation.runtime == prior.observation.runtime,
            "effect observation does not append confirmation or retire the compensation journal");
    }
    std::printf("adapter restore effect scenarios: %u/%u PASS\n", count, count);
}
void compensation_preparation_tests() {
    using Session = chast::DisplayDriverCompensationSession;
    unsigned count = 0;
    for (const std::string scenario : {"valid", "already-authorized", "unknown-intent", "unknown-effect", "confirmed-progress",
        "confirmed-regressed", "unplanned-start", "output-regressed", "live-source", "wrong-operation",
        "legacy-context", "stop-intent", "pending-command", "pending-effect", "competing-mode", "competing-topology",
        "durable-topology", "durable-mode", "pending-desktop", "pending-unreadable", "pending-desktop-late",
        "desktop-locked", "desktop-late", "package-failure", "package-unlocked", "package-change",
        "scan-failure", "scan-change", "partial", "runtime-failure", "runtime-incomplete", "runtime-change",
        "owner-failure", "owner-change", "owner-replaced", "topology-failure", "topology-change", "corrupt-compensation"}) {
        std::printf("\ncompensation preparation %s\n", scenario.c_str());
        CompensationPreparationFixture f(800 + ++count, scenario);
        const bool existing = scenario == "already-authorized" || scenario == "unknown-intent" || scenario == "unknown-effect" ||
            scenario == "confirmed-progress" || scenario == "confirmed-regressed" || scenario == "unplanned-start" || scenario == "output-regressed";
        if (existing) {
            if (scenario == "output-regressed") f.source.observed.inventory = f.source.inventory;
            require(f.source.authorize(f.source.operation), "prepare an existing audited compensation decision");
            if (scenario == "unknown-intent" || scenario == "unknown-effect" || scenario == "confirmed-progress" || scenario == "confirmed-regressed") {
                require(f.source.step(chast::DisplayDriverCompensationPhase::AdapterIntent, 0),
                    "prepare an unresolved prior action without executing it");
                if (scenario != "unknown-intent") f.source.observed.runtime[0].status = DN_STARTED;
                if (scenario == "confirmed-progress" || scenario == "confirmed-regressed")
                    require(f.source.step(chast::DisplayDriverCompensationPhase::AdapterDrained, 0) &&
                        f.source.step(chast::DisplayDriverCompensationPhase::AdapterConfirmed, 0), "persist independently confirmed fixture adapter progress");
            }
            session_readers.observed = f.source.observed;
            if (scenario == "confirmed-regressed") session_readers.observed.runtime[0].status = 0;
            if (scenario == "unplanned-start") session_readers.observed.runtime[2].status = DN_STARTED;
            if (scenario == "output-regressed") session_readers.observed.inventory = f.source.stopped;
        }
        if (scenario != "live-source") f.release_source();
        session_readers.failure = scenario;
        Handle blocker;
        if (scenario == "pending-command" || scenario == "corrupt-compensation") {
            blocker.value = CreateFileW((scenario == "pending-command" ? chast::display_driver_pending_path() :
                chast::display_driver_compensation_pending_path()).c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            require(blocker.value != INVALID_HANDLE_VALUE, "create only the isolated unresolved command or damaged compensation marker");
        }
        if (scenario == "pending-effect") blocker.value = CreateEventW(nullptr, TRUE, TRUE, chast::display_driver_pending_name);
        if (scenario == "competing-mode") blocker.value = CreateMutexW(nullptr, FALSE, L"Local\\chast-display-modes-v1");
        if (scenario == "competing-topology") blocker.value = CreateMutexW(nullptr, FALSE, L"Local\\chast-display-privacy-v1");
        if (scenario == "durable-topology" || scenario == "durable-mode") {
            require(CreateDirectoryW((f.local_root + L"\\Chast\\DisplayRecovery").c_str(), nullptr),
                "create isolated per-user recovery fixture directory");
            blocker.value = CreateFileW((scenario == "durable-topology" ? chast::display_topology_store_path() :
                chast::display_persistent_mode_store_path()).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            require(blocker.value != INVALID_HANDLE_VALUE, "hold an isolated unresolved desktop recovery marker");
        }
        auto session = Session::prepare(scenario == "wrong-operation" ? std::string(32, 'f') : f.source.operation, &f.source.error);
        const bool expected = scenario == "valid" || scenario == "already-authorized" || scenario == "unknown-intent" ||
            scenario == "unknown-effect" || scenario == "confirmed-progress";
        require(bool(session) == expected, "preparation requires exact journals, exclusion, locked package and stable complete evidence");
        if (!session) {
            require(!f.source.error.empty() && !session_package_locked(), "failed preparation explains its refusal and releases acquired package handles");
            if (scenario != "live-source") {
                Handle reclaimed;
                reclaimed.value = chast::open_display_driver_lifecycle_store(chast::display_driver_lifecycle_pending_path(),
                    f.source.operation, &f.source.error);
                require(reclaimed.value != INVALID_HANDLE_VALUE, "failed preparation releases its exclusive original lifecycle handle");
            }
            if (!existing && scenario != "corrupt-compensation")
                require(chast::display_driver_compensation_disk_idle(), "preparation failure never creates an administrator decision");
            if (scenario == "partial") require(session_readers.runtimes == 0, "partial devices are rejected before querying absent original devnodes");
            if (scenario == "live-source" || scenario == "wrong-operation" || scenario == "pending-command" ||
                scenario == "legacy-context" || scenario == "stop-intent" || scenario == "pending-desktop" ||
                scenario == "pending-unreadable" || scenario == "desktop-locked" || scenario == "corrupt-compensation" ||
                scenario == "pending-effect" || scenario == "competing-mode" || scenario == "competing-topology" ||
                scenario == "durable-topology" || scenario == "durable-mode")
                require(session_readers.packages == 0 && session_readers.inventories == 0,
                    "invalid ownership and competing desktop work are rejected before package or device collection");
            continue;
        }
        require(session_readers.inventories == 2 && session_readers.runtimes == 2 && session_readers.owners == 2 &&
            session_readers.topologies == 2 && session_readers.package_locked && session_package_locked(),
            "preparation brackets duplicate desktop/runtime/ownership reads with inventory while retaining the package lock");
        require(!Session::prepare(f.source.operation, &f.source.error), "another preparation owner cannot acquire the same lifecycle");
        require(!chast::DisplayChangeLease::mode(L"preparation-conflict", &f.source.error) &&
            !chast::DisplayChangeLease::topology_for_recovery(&f.source.error), "prepared compensation excludes normal mode and topology recovery");
        chast::DisplayDriverCompensationState record;
        if (scenario == "valid") {
            require(chast::display_driver_compensation_disk_idle() && !session->load_record(record, &f.source.error),
                "preparation alone neither records approval nor reports an authorized recovery");
            const auto launches = custody_launch_attempts;
            require(!session->handoff(&f.source.error) && !f.source.error.empty() && launches == custody_launch_attempts,
                "an unapproved preparation cannot launch a compensation custodian");
            require(!session->restore_next_adapter(&f.source.error) && launches == custody_launch_attempts,
                "preparation without an administrator decision cannot request adapter execution");
            const auto prior_scans = session_readers.inventories;
            require(session->authorize(&f.source.error) && session_readers.inventories == prior_scans + 2 &&
                session->load_record(record, &f.source.error) && record.sequence == 1,
                "an explicit authorization recollects live evidence before publishing CDC1");
        } else require(session->load_record(record, &f.source.error) &&
            record.sequence == (scenario == "confirmed-progress" ? 4u :
                scenario == "unknown-intent" || scenario == "unknown-effect" ? 2u : 1u),
            "resumed preparation preserves the prior phase without advancing or replaying it");
        require(!session->authorize(&f.source.error), "a prepared existing administrator decision cannot be replaced");
        session.reset();
        require(!session_package_locked() && !chast::display_driver_compensation_disk_idle(),
            "dropping preparation releases file locks while preserving durable compensation obligations");
        auto resumed = Session::prepare(f.source.operation, &f.source.error);
        require(resumed && resumed->load_record(record, &f.source.error), "a fresh owner reacquires resources and rereads unchanged recovery evidence");
    }
    for (const std::string scenario : {"owner-replaced", "runtime-change", "desktop-late", "pending-desktop-late", "boot-changed", "other-thread", "flush"}) {
        std::printf("\ncompensation prepared authorization %s\n", scenario.c_str());
        CompensationPreparationFixture f(800 + ++count);
        f.release_source();
        auto session = Session::prepare(f.source.operation, &f.source.error);
        require(session != nullptr, "prepare an initially eligible compensation session");
        session_readers.failure = scenario;
        if (scenario == "boot-changed") ++compensation_live_context.boot_id;
        bool authorized = false;
        fail_store_flush = scenario == "flush";
        if (scenario == "other-thread") {
            std::thread worker([&] { authorized = session->authorize(&f.source.error); }); worker.join();
        } else authorized = session->authorize(&f.source.error);
        fail_store_flush = false;
        require(!authorized && !f.source.error.empty() && session_package_locked(),
            "authorization rechecks changed live state, owner thread and durable publication while retaining resources");
        require(chast::display_driver_compensation_disk_idle(),
            "failed authorization publication leaves no final compensation marker");
        chast::DisplayDriverCompensationObservation observed = f.source.observed;
        chast::DisplayDriverCompensationAssessment assessment;
        if (scenario != "other-thread" && scenario != "flush") require(!session->observe(observed, assessment, &f.source.error) &&
            observed.runtime.empty() && observed.topology.empty() && assessment.stopped_originally_running.empty(),
            "failed refreshed evidence clears stale observations and candidate lists");
        session.reset();
        require(!session_package_locked(), "failed authorization resources release when the owner closes");
    }
    std::printf("compensation preparation scenarios: %u/%u PASS\n", count, count);
}
void custody_load_context() {
    Handle lifecycle, compensation;
    lifecycle.value = CreateFileW(chast::display_driver_lifecycle_pending_path().c_str(), GENERIC_READ | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    compensation.value = CreateFileW(chast::display_driver_compensation_pending_path().c_str(), GENERIC_READ | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    chast::DisplayDriverLifecycleState original;
    chast::DisplayDriverCompensationState record;
    chast::DisplayUninstallTopology desktop;
    std::string error;
    require(lifecycle.value != INVALID_HANDLE_VALUE && compensation.value != INVALID_HANDLE_VALUE &&
        chast::load_display_driver_lifecycle_store(lifecycle.value, original, &error) &&
        chast::load_display_driver_compensation_store(compensation.value, lifecycle.value, record, &error) &&
        chast::decode_display_uninstall_topology(original.restore_baseline.topology, desktop, &error),
        "load only isolated compensation fixtures in the new owner process");
    compensation_live_context = desktop.desktop;
    session_readers = {}; session_readers.observed = record.observation;
}
int custody_owner(const std::wstring& scenario) {
    Mapping mapping(map_name(), false);
    custody_load_context();
    custody_failure.clear();
    for (wchar_t value : scenario) custody_failure.push_back(static_cast<char>(value));
    std::string error;
    // The operation ID is read from its isolated CDC1 rather than guessed.
    Handle source;
    source.value = CreateFileW(chast::display_driver_lifecycle_pending_path().c_str(), GENERIC_READ | READ_CONTROL,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    chast::DisplayDriverLifecycleState original;
    require(chast::load_display_driver_lifecycle_store(source.value, original, &error), "read fixture operation identity");
    CloseHandle(source.value); source.value = nullptr;
    auto session = chast::DisplayDriverCompensationSession::prepare(original.operation_id, &error);
    require(session != nullptr, "prepare compensation in a separate parent process");
    if (scenario == L"pre-handoff-death") {
        HANDLE topology_marker = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\chast-display-privacy-v1");
        require(topology_marker != nullptr,
            "prepared owner has created the exclusive display topology marker before custody handoff");
        CloseHandle(topology_marker);
        require(
            !chast::DisplayChangeLease::mode(L"pre-handoff-conflict", &error) &&
            !chast::DisplayChangeLease::topology_for_recovery(&error),
            "prepared owner holds the display exclusion before custody handoff");
        InterlockedExchange(&state->ready, 1);
        Sleep(INFINITE);
    }
    auto guard = session->handoff(&error);
    const bool rejected = scenario == L"create-failed" || scenario == L"wrong-version" || scenario == L"bad-context" ||
        scenario == L"late-ready" || scenario.starts_with(L"invalid-");
    if (!guard) {
        require(rejected && !error.empty(), "failed custody startup refuses all worker execution");
        chast::DisplayDriverCompensationState record;
        require(!session->load_record(record, &error), "failed or uncertain handoff freezes shared journal access");
        InterlockedExchange(&state->result, 1); InterlockedExchange(&state->ready, 1);
        return 0;
    }
    require(!rejected && guard->ready() && guard->job(), "custody acknowledges retained resources before any worker can start");
    InterlockedExchange(&state->guardian, guard->process_id());
    chast::DisplayDriverCompensationState record;
    require(!session->load_record(record, &error) && !session->authorize(&error), "handed-off preparation cannot reuse shared journal handles");
    session.reset();
    require(session_package_locked(), "custodians retain the verified fixture package after preparation closes");
    if (scenario != L"no-work" && scenario != L"death-before-work") {
        chast::Attributes attributes;
        HANDLE job = guard->job();
        require(attributes.init(1) && attributes.set(PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof(job)),
            "assign the fake compensation worker atomically to its supervised job");
        std::wstring command = L"\"" + executable() + L"\" --custody-worker " + scenario;
        STARTUPINFOEXW startup{}; startup.StartupInfo.cb = sizeof(startup); startup.lpAttributeList = attributes.list;
        PROCESS_INFORMATION child{};
        require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &child),
            "start only an isolated memory-state worker after custody acknowledgment");
        InterlockedExchange(&state->installer, child.dwProcessId); CloseHandle(child.hThread); CloseHandle(child.hProcess);
        require(until([] { return state->checkpoint == 2; }), "fake worker or its descendant entered the supervised job");
    }
    InterlockedExchange(&state->ready, 1);
    if (scenario == L"helper-crash" || scenario == L"helper-crash-drop") {
        require(until([&] { return !guard->ready(); }) && !guard->job(), "a lost helper immediately prevents further worker launches");
        if (scenario == L"helper-crash-drop") guard.reset();
        else require(guard->release_and_wait(10, &error) == chast::DisplayCompensationGuardWait::Pending,
            "helper death cannot report release while its worker termination is unresolved");
        InterlockedExchange(&state->result, 1);
        if (guard) require(guard->release_and_wait(7000, &error) == chast::DisplayCompensationGuardWait::Failed && !error.empty(),
            "abnormal helper exit remains a failure after parent supervision drains the worker tree");
        else require(until([] { return !session_package_locked() && installer_tree_drained(); }),
            "parent supervision outlives the public guard and retains resources until drain");
        return 0;
    }
    if (scenario == L"orphan" || scenario == L"death-before-work") {
        require(until([] { return state->release != 0; }), "test runner controls the parent-death checkpoint");
        return 0;
    }
    if (scenario == L"drop-owner") { guard.reset(); InterlockedExchange(&state->result, 1); return 0; }
    if (scenario != L"no-work") {
        require(guard->release_and_wait(10, &error) == chast::DisplayCompensationGuardWait::Pending && !guard->ready() && !guard->job(),
            "release timeout keeps the independent custodian until every worker exits and closes further launch access");
        InterlockedExchange(&state->result, 1);
    }
    require(guard->release_and_wait(7000, &error) == chast::DisplayCompensationGuardWait::Released,
        "custody releases only after its full worker tree drains");
    InterlockedExchange(&state->result, 1);
    return 0;
}
int custody_worker(const std::wstring& scenario) {
    Mapping mapping(map_name(), false);
    if (scenario == L"descendant") {
        std::wstring command = L"\"" + executable() + L"\" --custody-worker descendant-leaf";
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
        require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child), "fake worker creates a job-inheriting descendant then exits");
        InterlockedExchange(&state->descendant, child.dwProcessId); CloseHandle(child.hThread); CloseHandle(child.hProcess);
        return 0;
    }
    InterlockedExchange(&state->checkpoint, 2);
    require(until([] { return state->release != 0; }), "test runner releases the isolated compensation worker");
    InterlockedIncrement(&state->writes); return 0;
}
void compensation_custody_rejection_tests() {
    unsigned count = 0;
    for (const std::string scenario : {"operation", "decision", "sequence", "phase", "adapter-index", "not-admin",
        "empty-package", "excess-packages", "duplicate-package", "package-event", "wrong-topology", "swapped-journals"}) {
        std::printf("\ncompensation custody rejection %s\n", scenario.c_str());
        CompensationPreparationFixture f(1100 + ++count);
        require(f.source.authorize(f.source.operation), "prepare the isolated handoff binding rejection fixture");
        chast::DisplayDriverCompensationState record;
        require(chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, record, &f.source.error),
            "load the exact original compensation binding for rejection tests");
        Handle topology, package, wrong;
        topology.value = CreateMutexW(nullptr, FALSE, L"Local\\chast-display-privacy-v1");
        require(topology.value && GetLastError() != ERROR_ALREADY_EXISTS, "reserve the isolated handoff topology marker");
        package.value = CreateFileW(session_package_path().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        wrong.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        require(package.value != INVALID_HANDLE_VALUE && wrong.value, "retain only fixture package and wrong-type event handles");
        std::vector<uintptr_t> packages{reinterpret_cast<uintptr_t>(package.value)};
        if (scenario == "operation") record.operation_id[0] = record.operation_id[0] == 'a' ? 'b' : 'a';
        if (scenario == "decision") record.authorization.decision_id[0] = record.authorization.decision_id[0] == 'a' ? 'b' : 'a';
        if (scenario == "sequence") ++record.sequence;
        if (scenario == "phase") record.phase = chast::DisplayDriverCompensationPhase::AdapterIntent;
        if (scenario == "adapter-index") record.adapter_index = 0;
        if (scenario == "empty-package") packages.clear();
        if (scenario == "excess-packages") packages.resize(97, reinterpret_cast<uintptr_t>(package.value));
        if (scenario == "duplicate-package") packages.push_back(packages[0]);
        if (scenario == "package-event") packages[0] = reinterpret_cast<uintptr_t>(wrong.value);
        deny_compensation_administrator = scenario == "not-admin";
        const auto launches = custody_launch_attempts;
        auto guard = chast::DisplayDriverCompensationGuard::start(
            scenario == "swapped-journals" ? f.source.compensation.value : f.source.lifecycle.value,
            scenario == "swapped-journals" ? f.source.lifecycle.value : f.source.compensation.value,
            scenario == "wrong-topology" ? wrong.value : topology.value, packages, record, &f.source.error);
        deny_compensation_administrator = false;
        require(!guard && !f.source.error.empty() && custody_launch_attempts == launches,
            "invalid resources or stale decision binding are rejected before creating any helper");
        require(chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, record, &f.source.error) &&
            record.sequence == 1 && record.phase == chast::DisplayDriverCompensationPhase::Authorized,
            "rejected handoff preserves the original authorization without publishing execution intent");
    }
    std::printf("compensation custody rejection scenarios: %u/%u PASS\n", count, count);
}
void compensation_custody_tests() {
    unsigned count = 0;
    for (const std::wstring scenario : {L"no-work", L"normal", L"descendant", L"orphan", L"death-before-work", L"pre-handoff-death",
        L"drop-owner", L"create-failed", L"wrong-version", L"bad-context", L"late-ready", L"helper-crash", L"helper-crash-drop",
        L"invalid-duplicate", L"invalid-alias", L"invalid-inheritance", L"invalid-topology", L"invalid-job"}) {
        std::printf("\ncompensation custody %ls\n", scenario.c_str());
        CompensationPreparationFixture f(1000 + ++count);
        require(f.source.authorize(f.source.operation), "persist isolated compensation decision before resource handoff");
        const auto journal_bytes = [](HANDLE file) {
            LARGE_INTEGER length{}, start{}; DWORD read = 0;
            require(GetFileSizeEx(file, &length) && length.QuadPart > 0 && length.QuadPart < 1024 * 1024,
                "measure bounded custody fixture evidence");
            std::vector<BYTE> bytes(static_cast<size_t>(length.QuadPart));
            require(SetFilePointerEx(file, start, nullptr, FILE_BEGIN) &&
                ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) && read == bytes.size(),
                "read exact pre/post custody journal bytes");
            return bytes;
        };
        const auto original_bytes = journal_bytes(f.source.compensation.value);
        const auto original_lifecycle_bytes = journal_bytes(f.source.lifecycle.value);
        f.release_source();
        const auto name = L"chast-compensation-custody-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(count);
        SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", name.c_str());
        Mapping map(name, true);
        if (scenario == L"bad-context") state->effect_stage = 4;
        if (scenario == L"late-ready") state->effect_stage = 5;
        const bool helper_crash = scenario == L"helper-crash" || scenario == L"helper-crash-drop";
        if (helper_crash) state->effect_stage = 6;
        if (scenario == L"invalid-duplicate") state->effect_stage = 8;
        if (scenario == L"invalid-alias") state->effect_stage = 9;
        if (scenario == L"invalid-inheritance") state->effect_stage = 10;
        if (scenario == L"invalid-topology") state->effect_stage = 11;
        if (scenario == L"invalid-job") state->effect_stage = 12;
        Handle parent, helper;
        struct Cleanup {
            Handle& parent;
            ~Cleanup() {
                InterlockedExchange(&state->effect_stage, 7);
                InterlockedExchange(&state->release, 1);
                if (parent.value) stop(GetProcessId(parent.value));
                stop(state->installer); stop(state->descendant); stop(state->guardian);
                SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", nullptr);
            }
        } cleanup{parent};
        std::wstring command = L"\"" + executable() + L"\" --custody-owner " + scenario;
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
        require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child), "launch isolated compensation parent");
        parent.value = child.hProcess; CloseHandle(child.hThread);
        require(until([&] { return state->ready || WaitForSingleObject(parent.value, 0) == WAIT_OBJECT_0; }, 20000) && state->ready,
            "compensation parent reaches its handoff or safe-failure checkpoint");
        const bool has_work = scenario == L"normal" || scenario == L"descendant" || scenario == L"orphan" || scenario == L"drop-owner" || helper_crash;
        if (state->guardian) helper.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, state->guardian);
        if (scenario == L"pre-handoff-death") {
            HANDLE topology_marker = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\chast-display-privacy-v1");
            const bool marker_held = topology_marker != nullptr;
            if (topology_marker) CloseHandle(topology_marker);
            require(session_package_locked() && marker_held &&
                !chast::DisplayChangeLease::mode(L"pre-handoff-conflict", &f.source.error) &&
                !chast::DisplayChangeLease::topology_for_recovery(&f.source.error) && !state->writes,
                "owner death checkpoint holds package and display capabilities without starting a worker");
        }
        if (scenario == L"orphan" || scenario == L"death-before-work" || scenario == L"pre-handoff-death") {
            stop(GetProcessId(parent.value));
            require(WaitForSingleObject(parent.value, 3000) == WAIT_OBJECT_0,
                scenario == L"pre-handoff-death" ? "terminate the isolated owner after lease acquisition but before custody handoff" :
                    "terminate only the fixture parent after acknowledged custody");
            if (scenario == L"pre-handoff-death") {
                require(until([] { return !session_package_locked(); }),
                    "process death releases only volatile preparation resources");
                HANDLE topology_marker = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\chast-display-privacy-v1");
                const bool marker_released = !topology_marker && GetLastError() == ERROR_FILE_NOT_FOUND;
                if (topology_marker) CloseHandle(topology_marker);
                require(marker_released && !chast::DisplayChangeLease::topology(&f.source.error) &&
                    !chast::DisplayChangeLease::mode(L"pre-handoff-reacquire", &f.source.error),
                    "volatile lease is released after owner death while durable lifecycle evidence still blocks new changes");
            }
        }
        if (has_work) {
            require(helper.value && WaitForSingleObject(helper.value, 0) == WAIT_TIMEOUT && session_package_locked() && !state->writes,
                "helper retains package while a worker or descendant is still running after owner release/death");
            Handle competing;
            competing.value = chast::open_display_driver_lifecycle_store(chast::display_driver_lifecycle_pending_path(), f.source.operation, &f.source.error);
            require(competing.value == INVALID_HANDLE_VALUE && !chast::DisplayChangeLease::topology_for_recovery(&f.source.error),
                "orphan custody preserves original journal exclusivity and display exclusion");
            if (helper_crash) {
                stop(state->guardian);
                require(until([] { return state->result == 1 && state->effect_checks == 1; }) && session_package_locked() && !installer_tree_drained(),
                    "parent retains package and job after helper crash even when public custody owner is gone");
                InterlockedExchange(&state->effect_stage, 7);
            } else InterlockedExchange(&state->release, 1);
        }
        require(WaitForSingleObject(parent.value, 10000) == WAIT_OBJECT_0, "fixture parent terminates after custody result");
        if (scenario != L"orphan" && scenario != L"death-before-work" && scenario != L"pre-handoff-death") {
            DWORD code = 99;
            require(GetExitCodeProcess(parent.value, &code) && code == 0 && state->result == 1,
                "parent verifies safe success or explicit failed handoff without running device code");
        }
        if (helper.value) require(WaitForSingleObject(helper.value, 7000) == WAIT_OBJECT_0, "helper releases after complete process-tree drain");
        require(until([&] { return !session_package_locked(); }) && state->writes == (has_work && !helper_crash ? 1 : 0),
            "resource handoff runs no extra work and finally releases only fixture package locks");
        f.source.lifecycle.value = chast::open_display_driver_lifecycle_store(chast::display_driver_lifecycle_pending_path(), f.source.operation, &f.source.error);
        f.source.compensation.value = chast::open_display_driver_compensation_store(f.source.lifecycle.value, f.source.operation, &f.source.error);
        require(f.source.lifecycle.value != INVALID_HANDLE_VALUE && f.source.compensation.value != INVALID_HANDLE_VALUE &&
            journal_bytes(f.source.compensation.value) == original_bytes &&
            journal_bytes(f.source.lifecycle.value) == original_lifecycle_bytes && !chast::display_driver_compensation_disk_idle(),
            "resource release never advances, retires or rewrites lifecycle or compensation evidence");
    }
    std::printf("compensation custody process scenarios: %u/%u PASS\n", count, count);
}
bool execution_success(LONG scenario) {
    return scenario == 1 || scenario == 2 || scenario == 3 || scenario == 4 || scenario == 5 ||
        scenario == 13 || scenario == 14 || scenario == 25 || scenario == 38;
}
int execution_owner() {
    Mapping map(map_name(), false); execution_test_mode = true;
    custody_load_context();
    Handle source;
    source.value = CreateFileW(chast::display_driver_lifecycle_pending_path().c_str(), GENERIC_READ | READ_CONTROL,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    chast::DisplayDriverLifecycleState original; std::string error;
    require(chast::load_display_driver_lifecycle_store(source.value, original, &error), "read exact fixture operation for supervised execution");
    CloseHandle(source.value); source.value = nullptr;
    auto session = chast::DisplayDriverCompensationSession::prepare(original.operation_id, &error);
    require(session != nullptr, "prepare compensation with its real isolated package and journal locks");
    auto guard = session->restore_next_adapter(&error);
    if (state->compensation_case == 20) {
        require(!guard && !error.empty(), "late helper readiness never arms a device action");
        InterlockedExchange(&state->ready, 1); InterlockedExchange(&state->result, 1); return 0;
    }
    require(guard && !guard->job(), "execution helper owns its job exclusively; caller cannot add extra workers");
    chast::DisplayDriverCompensationState record;
    require(!session->load_record(record, &error) && !session->restore_next_adapter(&error),
        "parent journal access and additional execution are frozen after handoff");
    session.reset();
    InterlockedExchange(&state->ready, 1);
    if (state->compensation_case == 2 || state->compensation_case == 7 || state->compensation_case == 21) {
        require(until([] { return state->ownership_commits != 0; }), "runner controls only this fixture parent's death"); return 0;
    }
    if (state->compensation_case == 3) {
        require(until([] { return state->effect_observed == LONG(chast::DisplayDriverCompensationPhase::AdapterIntent); }),
            "the original owner exits only after the action intent is durable");
        guard.reset(); InterlockedExchange(&state->result, 1); return 0;
    }
    if (state->compensation_case == 4) {
        require(guard->release_and_wait(10, &error) == chast::DisplayCompensationGuardWait::Pending,
            "bounded caller wait leaves adapter execution with its independent coordinator");
        InterlockedExchange(&state->result, 2);
    }
    const auto wait = guard->release_and_wait(14000, &error);
    require(wait == (execution_success(state->compensation_case) ? chast::DisplayCompensationGuardWait::Released : chast::DisplayCompensationGuardWait::Failed),
        "guardian exit reports only confirmed adapter completion as clean; pending and lost supervision are failures");
    InterlockedExchange(&state->result, 1); return 0;
}
void compensation_execution_tests() {
    using Phase = chast::DisplayDriverCompensationPhase;
    unsigned count = 0;
    for (const auto& item : std::vector<std::pair<LONG, const char*>>{{1,"success"},{2,"orphan"},{3,"drop-owner"},{4,"caller-timeout"},
        {5,"descendant"},{6,"helper-crash"},{7,"both-crash"},{8,"create-failed"},{9,"intent-flush"},{10,"drain-flush"},{11,"confirm-flush"},
        {12,"no-effect"},{13,"late-effect"},{14,"failed-request-with-effect"},{15,"restart"},{16,"unknown-restart"},{17,"worker-crash"},
        {18,"wrong-worker-binding"},{20,"late-ready"},{21,"orphan-before-worker"},{22,"helper-before-worker"},{23,"worker-context"},
        {24,"external-start"},{25,"second-adapter"},{26,"intent-short-write"},{27,"drain-short-write"},{28,"confirm-short-write"},
        {29,"forged-worker-result"},{30,"worker-revalidation-failed"},{31,"ownership-after-effect"},{32,"failed-request-needs-restart"},
        {33,"context-after-effect"},{34,"invalid-worker-flags"},{35,"invalid-worker-submission"},
        {38,"resume-failed-before-worker-start"},
        {36,"worker-exit-with-receipt"},{37,"failed-request-unknown-restart"}}) {
        const auto scenario = item.first;
        std::printf("\ncompensation execution %s\n", item.second);
        CompensationPreparationFixture f(1400 + ++count);
        require(f.source.authorize(f.source.operation), "persist an explicit isolated administrator decision before execution");
        if (scenario == 25) {
            require(f.source.step(Phase::AdapterIntent, 0), "prepare a previously started first adapter action");
            f.source.observed.runtime[0].status = DN_STARTED;
            require(f.source.step(Phase::AdapterDrained, 0) && f.source.step(Phase::AdapterConfirmed, 0), "confirm only the first fixture adapter before continuing");
        }
        f.release_source();
        const auto name = L"chast-compensation-execute-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(count);
        SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", name.c_str());
        Mapping map(name, true); state->compensation_case = scenario;
        if (scenario == 25) state->runtime_mask = 1;
        if (scenario == 20) state->effect_stage = 5;
        Handle parent, helper;
        struct Cleanup {
            Handle& parent;
            ~Cleanup() {
                InterlockedExchange(&state->release, 1); InterlockedExchange(&state->effect_stage, 1);
                InterlockedExchange(&state->ownership_commits, 1);
                if (parent.value) stop(GetProcessId(parent.value));
                stop(state->installer); stop(state->descendant); stop(state->guardian);
                SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", nullptr);
            }
        } cleanup{parent};
        std::wstring command = L"\"" + executable() + L"\" --compensation-execution-owner";
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
        require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, nullptr, &startup, &child), "launch only an isolated compensation execution owner");
        parent.value = child.hProcess; CloseHandle(child.hThread);
        require(until([&] { return state->ready || WaitForSingleObject(parent.value, 0) == WAIT_OBJECT_0; }, 20000) && state->ready,
            "owner reaches confirmed handoff or an unarmed timeout");
        if (state->guardian) helper.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, state->guardian);
        const bool before_worker = scenario == 21 || scenario == 22;
        const bool has_api = scenario != 8 && scenario != 9 && scenario != 18 && scenario != 20 && scenario != 21 && scenario != 22 && scenario != 23 && scenario != 26 && scenario != 30 && scenario != 38;
        if (before_worker) {
            require(until([] { return state->checkpoint == 1; }) && state->effect_observed != LONG(Phase::AdapterIntent) && !state->commands,
                "worker creation remains suspended before the durable intent and no API can run");
            stop(scenario == 21 ? GetProcessId(parent.value) : state->guardian);
            InterlockedExchange(&state->effect_stage, 1);
        }
        if (has_api) {
            require(until([&] { return state->checkpoint == 2 || WaitForSingleObject(parent.value, 0) == WAIT_OBJECT_0 && scenario != 2 && scenario != 3 && scenario != 21; }) &&
                state->checkpoint == 2 && state->commands == 1 && !state->writes && session_package_locked(),
                "one exact worker is supervised under package locks before any simulated effect completes");
            require(state->effect_observed == LONG(Phase::AdapterIntent), "neither process startup nor worker return can invent drain or effect confirmation");
            if (scenario == 4) require(until([] { return state->result == 2; }), "observe the caller timeout while independent work remains live");
            if (scenario == 2 || scenario == 7) stop(GetProcessId(parent.value));
            if (scenario == 6 || scenario == 7) stop(state->guardian);
            if (scenario != 6 && scenario != 7) InterlockedExchange(&state->release, 1);
            if (scenario == 13) {
                require(until([] { return state->effect_observed == LONG(Phase::AdapterDrained); }) && session_package_locked(),
                    "a completed request retains resources while independently waiting for its delayed effect");
                InterlockedOr(&state->runtime_mask, 1);
            }
        }
        require(WaitForSingleObject(parent.value, 16000) == WAIT_OBJECT_0, "fixture owner completes or was explicitly terminated");
        if (scenario != 2 && scenario != 7 && scenario != 21) {
            DWORD exit = 99;
            require(GetExitCodeProcess(parent.value, &exit) && !exit && state->result == 1, "owner verifies the expected execution outcome");
        }
        if (helper.value) require(WaitForSingleObject(helper.value, 14000) == WAIT_OBJECT_0, "independent coordinator finishes or was explicitly terminated");
        require(until([] { return !session_package_locked() && installer_tree_drained(); }),
            "resources release only after all isolated worker descendants have ended, including both-supervisor death");
        require(state->commands == (has_api ? 1 : 0), "execution never replays a request or starts an originally stopped adapter");
        f.source.lifecycle.value = chast::open_display_driver_lifecycle_store(chast::display_driver_lifecycle_pending_path(), f.source.operation, &f.source.error);
        f.source.compensation.value = chast::open_display_driver_compensation_store(f.source.lifecycle.value, f.source.operation, &f.source.error);
        if (scenario == 26 || scenario == 27 || scenario == 28) {
            require(f.source.lifecycle.value != INVALID_HANDLE_VALUE && f.source.compensation.value == INVALID_HANDLE_VALUE &&
                !chast::display_driver_compensation_disk_idle(), "short journal writes retain unreadable pending evidence and cannot authorize continuation");
            const auto launches = custody_launch_attempts;
            f.release_source();
            require(!chast::DisplayDriverCompensationSession::prepare(f.source.operation, &f.source.error) && launches == custody_launch_attempts,
                "fresh preparation cannot turn a torn action journal into another device request");
            continue;
        }
        chast::DisplayDriverCompensationState record;
        require(f.source.lifecycle.value != INVALID_HANDLE_VALUE && f.source.compensation.value != INVALID_HANDLE_VALUE &&
            chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, record, &f.source.error),
            "a fresh reader obtains the original bound compensation record after supervision releases");
        const auto expected_phase = scenario == 38 ? Phase::AdapterDrained : execution_success(scenario) || scenario == 11 ? Phase::AdapterConfirmed :
            scenario == 8 || scenario == 20 || scenario == 21 || scenario == 22 ? Phase::Authorized :
            scenario == 6 || scenario == 7 || scenario == 9 || scenario == 24 || scenario == 31 || scenario == 33 ? Phase::AdapterIntent : Phase::AdapterDrained;
        if (record.phase != expected_phase) std::printf("phase actual=%u expected=%u error=%s\n", UINT(record.phase), UINT(expected_phase), f.source.error.c_str());
        require(record.phase == expected_phase && record.operation_id == f.source.operation && !chast::display_driver_compensation_disk_idle(),
            "device evidence determines the retained phase; no adapter action retires the full compensation transaction");
        const bool has_result = record.phase == Phase::AdapterDrained || record.phase == Phase::AdapterConfirmed;
        require(record.journal_version == 3 && record.execution.recorded == has_result,
            "actual process execution durably records request evidence only after the observed full job drain");
        if (has_result) {
            const bool trusted = scenario != 17 && scenario != 18 && scenario != 29 && scenario != 34 && scenario != 35 && scenario != 36;
            require(record.execution.worker_exit_known && record.execution.receipt_valid == trusted,
                "persisted receipt trust follows actual worker exit and complete binding validation");
            using Submission = chast::DisplayAdapterRestoreSubmission;
            if (scenario == 14 || scenario == 32 || scenario == 37)
                require(record.execution.request.submission == Submission::SubmissionFailed && record.execution.request.system_error == ERROR_GEN_FAILURE,
                    "failed real worker requests preserve the original OS error in CDC2");
            if (scenario == 15 || scenario == 32) require(record.execution.request.install_flags_known && record.execution.request.restart_required,
                "restart obligations survive independent helper completion and a fresh journal reader");
            if (scenario == 16 || scenario == 37) require(!record.execution.request.install_flags_known,
                "unknown restart results remain unknown after independent execution");
            if (scenario == 17) require(record.execution.worker_exit_code == 77 && !record.execution.receipt_valid,
                "crash after a device effect records actual exit status without inventing a request receipt");
            if (scenario == 23 || scenario == 30) require(record.execution.request.submission == Submission::NotSubmitted,
                "worker revalidation refusal is durable and cannot be mistaken for a failed submitted request");
            if (scenario == 38) require(record.execution.request.submission == Submission::WorkerNeverStarted &&
                record.execution.worker_exit_code == chast::kDisplayCompensationWorkerNeverStartedExitCode,
                "failed ResumeThread is recorded as a proven no-start instead of an unresolved intent");
        }
        uint32_t next = UINT32_MAX;
        const bool may_continue = chast::next_display_driver_compensation_adapter(record, next, &f.source.error);
        if (scenario == 38) {
            require(record.phase == Phase::AdapterDrained && may_continue && next == record.adapter_index &&
                !chast::display_adapter_execution_allows_confirmation(record.execution, &f.source.error),
                "only the exact stage with a durable never-started receipt may be retried; it cannot be falsely confirmed");
        } else if (record.phase == Phase::AdapterIntent || record.phase == Phase::AdapterDrained || scenario == 25) {
            require(!may_continue, "unknown actions and exhausted adapter plans cannot be replayed by the next-action selector");
            f.release_source();
            session_readers = {}; session_readers.observed = record.observation;
            for (size_t i = 0; i < session_readers.observed.runtime.size(); ++i)
                session_readers.observed.runtime[i].status = (state->runtime_mask & (LONG(1) << i)) ? DN_STARTED : 0;
            const auto launches = custody_launch_attempts;
            auto retry = chast::DisplayDriverCompensationSession::prepare(f.source.operation, &f.source.error);
            require((!retry || !retry->restore_next_adapter(&f.source.error)) && custody_launch_attempts == launches,
                "a reopened recovery session cannot replay a drained/unknown action or repeat an exhausted plan");
            if (retry && record.phase == Phase::AdapterDrained) {
                if (scenario == 12) session_readers.observed.runtime[0].status = DN_STARTED;
                const bool confirmed = retry->confirm_drained_adapter(&f.source.error);
                require(confirmed == (scenario == 12 || scenario == 10) && custody_launch_attempts == launches && state->commands == (has_api ? 1 : 0),
                    "fresh effect-only recovery uses durable worker evidence without another request, even after a delayed effect or drain flush failure");
            }
        }
        else if (record.phase == Phase::AdapterConfirmed)
            require(may_continue && next == 2, "the next action skips the originally stopped middle adapter");
    }
    std::printf("compensation execution process scenarios: %u/%u PASS\n", count, count);
}
void compensation_interactive_desktop_tests() {
    unsigned count = 0;
    for (const std::string scenario : {"valid", "session-zero", "missing-boot", "session-unreadable", "wrong-session",
        "wts-failed", "wts-truncated", "wts-level", "wts-session", "locked", "unknown-lock", "disconnected",
        "wrong-station", "wrong-thread", "secure-input", "input-unavailable", "name-failed", "name-unbounded",
        "name-unterminated", "name-tail"}) {
        desktop_boundary = {}; desktop_boundary.active = true; desktop_boundary.scenario = scenario;
        auto context = uninstall_desktop_fixture().desktop;
        if (scenario == "session-zero") context.session_id = 0;
        if (scenario == "missing-boot") { context.boot_id = 0; context.has_boot_id = false; }
        std::string error;
        const bool ready = chast::display_uninstall_desktop_ready(context, &error);
        desktop_boundary.active = false;
        require(ready == (scenario == "valid") && (ready || !error.empty()),
            "compensation requires complete active unlocked WTS evidence and matching default desktop identities");
        require(desktop_boundary.desktop_opened == desktop_boundary.desktop_closed &&
            desktop_boundary.desktop_closed <= 1 && desktop_boundary.wts_freed <= 1,
            "desktop readiness releases owned handles and never closes borrowed process/thread desktops");
        ++count;
    }
    std::printf("compensation interactive desktop scenarios: %u/%u PASS\n", count, count);
}
void compensation_store_tests() {
    using Phase = chast::DisplayDriverCompensationPhase;
    using LifecyclePhase = chast::DisplayDriverLifecyclePhase;
    using StoredFrame = chast::compensation_detail::CompensationFrame;
    unsigned count = 0;
    for (const std::string scenario : {"valid", "not-admin", "empty-id", "wrong-id", "stop-intent",
        "remove-intent", "removed", "abandoned", "no-topology", "no-runtime", "wrong-package", "wrong-owner",
        "originally-stopped-started", "foreign-owner", "session-change", "external-monitor", "physical-changed",
        "pending-command", "torn", "flush", "untrusted", "harden-failure", "legacy-context"}) {
        std::printf("\ncompensation authorization %s\n", scenario.c_str());
        CompensationFixture fixture(500 + ++count, scenario);
        auto& evidence = fixture.observed;
        if (scenario == "no-runtime") evidence.runtime.pop_back();
        if (scenario == "wrong-package") evidence.verified_package_sha256[0] = 'b';
        if (scenario == "wrong-owner") evidence.ownership.transaction_id[0] = 'a';
        if (scenario == "originally-stopped-started") evidence.runtime[1].status = DN_STARTED;
        if (scenario == "session-change" || scenario == "physical-changed") {
            chast::DisplayUninstallTopology desktop;
            require(chast::decode_display_uninstall_topology(evidence.topology, desktop, &fixture.error), "decode test observation");
            if (scenario == "session-change") ++desktop.desktop.session_id;
            else ++desktop.layout.modes[0].sourceMode.position.x;
            require(chast::encode_display_uninstall_topology(desktop, evidence.topology, &fixture.error), "change test observation");
        }
        if (scenario == "external-monitor") {
            evidence.inventory.monitor_instances = {L"monitor\\external"}; evidence.inventory.active_monitors = 1;
        }
        if (scenario == "remove-intent" || scenario == "removed") {
            require(chast::append_display_driver_lifecycle_store(fixture.lifecycle.value, LifecyclePhase::RemoveIntent,
                fixture.stopped, &fixture.error), "prepare fixture remove intent");
            if (scenario == "removed") require(chast::append_display_driver_lifecycle_store(fixture.lifecycle.value,
                LifecyclePhase::RemoveConfirmed, driver_probe(chast::DisplayDriverAction::Remove, true), &fixture.error),
                "prepare fixture removal confirmation");
        }
        if (scenario == "abandoned") {
            chast::DisplayDriverLifecycleAcknowledgment decision;
            require(chast::make_ack(decision, &fixture.error) && chast::append_display_driver_lifecycle_store(fixture.lifecycle.value,
                LifecyclePhase::Abandoned, fixture.stopped, &fixture.error, &decision), "prepare a separate abandonment decision");
        }
        if (scenario == "pending-command") {
            Handle pending; pending.value = CreateFileW(chast::display_driver_pending_path().c_str(), GENERIC_WRITE, 0,
                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            require(pending.value != INVALID_HANDLE_VALUE, "publish an unresolved fixture command");
        }
        deny_compensation_administrator = scenario == "not-admin";
        deny_store_file = scenario == "untrusted";
        deny_store_hardening = scenario == "harden-failure";
        short_store_write = scenario == "torn"; fail_store_flush = scenario == "flush";
        const bool ok = fixture.authorize(scenario == "empty-id" ? "" : scenario == "wrong-id" ? std::string(32, 'f') : fixture.operation);
        deny_compensation_administrator = deny_store_file = deny_store_hardening = short_store_write = fail_store_flush = false;
        const bool expected = scenario == "valid" || scenario == "remove-intent";
        require(ok == expected, "authorization requires explicit operation, administrator and eligible original evidence");
        const bool marker = GetFileAttributesW(chast::display_driver_compensation_pending_path().c_str()) != INVALID_FILE_ATTRIBUTES;
        require(marker == expected,
            "failed publication keeps incomplete bytes under a temporary name and never publishes pending state");
        if (ok) {
            chast::DisplayDriverCompensationState saved;
            require(chast::load_display_driver_compensation_store(fixture.compensation.value, fixture.lifecycle.value, saved, &fixture.error) &&
                saved.operation_id == fixture.operation && saved.sequence == 1 && saved.adapter_mask == 5 &&
                !saved.authorization.decision_id.empty() && saved.phase == Phase::Authorized,
                "durable authorization binds both originally running adapters and an audited decision");
            require(chast::authorize_display_driver_compensation_store(fixture.lifecycle.value, fixture.operation,
                evidence, &fixture.error) == INVALID_HANDLE_VALUE, "existing authorization cannot be replaced");
        }
    }
    {
        ++count;
        CompensationFixture f(500 + count);
        require(f.authorize(f.operation), "authorize a two-adapter recovery with one originally disabled adapter");
        const auto refused = [&](Phase phase, uint32_t index, const char* message) {
            LARGE_INTEGER before{}, after{};
            require(GetFileSizeEx(f.compensation.value, &before) && !f.step(phase, index) &&
                GetFileSizeEx(f.compensation.value, &after) && before.QuadPart == after.QuadPart, message);
        };
        refused(Phase::AdapterIntent, 1, "cannot start an originally disabled adapter");
        refused(Phase::AdapterIntent, 2, "cannot reorder original adapter actions");
        refused(Phase::AdapterIntent, UINT32_MAX, "invalid adapter indices fail without shifts or writes");
        refused(Phase::OutputsIntent, UINT32_MAX, "cannot skip remaining adapters");
        deny_compensation_administrator = true;
        refused(Phase::AdapterIntent, 0, "continuation requires an elevated administrator too");
        deny_compensation_administrator = false;
        require(f.step(Phase::AdapterIntent, 0), "persist first adapter intent before execution");
        require(chast::open_display_driver_compensation_store(f.lifecycle.value, f.operation, &f.error) == INVALID_HANDLE_VALUE,
            "a second writer cannot acquire the compensation journal");
        CloseHandle(f.compensation.value); f.compensation.value = nullptr;
        require(chast::open_display_driver_compensation_store(f.lifecycle.value, std::string(32, 'f'), &f.error) == INVALID_HANDLE_VALUE,
            "reopening requires the exact operation identity");
        f.compensation.value = chast::open_display_driver_compensation_store(f.lifecycle.value, f.operation, &f.error);
        require(f.compensation.value != INVALID_HANDLE_VALUE, "new owner can inspect a durable unknown action");
        refused(Phase::AdapterIntent, 0, "reopening an unknown intent does not permit automatic replay");
        refused(Phase::AdapterConfirmed, 0, "effect observation cannot skip supervision drain evidence");
        require(f.step(Phase::AdapterDrained, 0), "process drain can be recorded before the adapter effect appears");
        refused(Phase::AdapterConfirmed, 0, "process exit alone cannot confirm a stopped adapter");
        f.observed.runtime[0].status = DN_STARTED;
        require(f.step(Phase::AdapterConfirmed, 0), "independently confirm the first adapter effect");
        refused(Phase::AdapterIntent, 0, "an already confirmed adapter cannot be executed twice");
        f.observed.runtime[2].status = DN_STARTED;
        refused(Phase::AdapterIntent, 2, "an adapter started outside its recorded action cannot be adopted");
        f.observed.runtime[2].status = 0;
        require(f.step(Phase::AdapterIntent, 2), "persist the next original adapter intent");
        f.observed.runtime[2].status = DN_STARTED;
        require(f.step(Phase::AdapterDrained, 2) && f.step(Phase::AdapterConfirmed, 2), "confirm the second intended adapter");
        f.observed.runtime[0].status = 0;
        refused(Phase::OutputsIntent, UINT32_MAX, "prior adapter confirmation expires when its effect disappears");
        f.observed.runtime[0].status = DN_STARTED;
        require(f.step(Phase::OutputsIntent) && f.step(Phase::OutputsDrained), "record the output action and process drain");
        refused(Phase::OutputsConfirmed, UINT32_MAX, "output confirmation requires every original PnP identity");
        f.observed.inventory = f.inventory; f.observed.inventory.monitor_instances[0] = L"monitor\\replacement";
        refused(Phase::OutputsConfirmed, UINT32_MAX, "equal output counts cannot substitute a different device identity");
        f.observed.inventory = f.inventory;
        require(f.step(Phase::OutputsConfirmed) && f.step(Phase::LayoutIntent) && f.step(Phase::LayoutDrained),
            "exact PnP restoration still requires separate active desktop confirmation");
        refused(Phase::LayoutConfirmed, UINT32_MAX, "a still inactive original output prevents layout confirmation");
        f.observed.topology = f.baseline.topology;
        require(f.step(Phase::LayoutConfirmed), "confirm the complete original desktop and modes");
        f.observed.inventory = f.stopped;
        refused(Phase::RollbackVerified, UINT32_MAX, "final verification repeats inventory checks instead of trusting prior phases");
        f.observed.inventory = f.inventory;
        require(f.step(Phase::RollbackVerified), "final verification confirms original runtime, inventory, ownership and desktop together");
        refused(Phase::RollbackVerified, UINT32_MAX, "terminal evidence cannot start or replay another action");
        chast::DisplayDriverCompensationState saved;
        require(chast::load_display_driver_compensation_store(f.compensation.value, f.lifecycle.value, saved, &f.error) &&
            saved.phase == Phase::RollbackVerified && saved.sequence == 14 && !chast::display_driver_compensation_disk_idle(),
            "verified evidence remains pending until coordinated lifecycle finalization exists");
        require(!chast::append_display_driver_lifecycle_store(f.lifecycle.value, LifecyclePhase::RemoveIntent, f.stopped, &f.error) &&
            !chast::retire_display_driver_lifecycle_store(f.lifecycle.value, &f.error), "ordinary lifecycle actions cannot bypass compensation");
        CloseHandle(f.compensation.value); f.compensation.value = nullptr;
        CloseHandle(f.lifecycle.value); f.lifecycle.value = nullptr;
        unsigned scans = 0;
        chast::DisplayDriverCompensationAssessment diagnostic;
        require(!chast::diagnose_display_driver_lifecycle_store(chast::display_driver_lifecycle_pending_path(),
            diagnostic, &f.error, [&] { ++scans; return f.stopped; }) && !scans,
            "ordinary diagnosis does not publish another plan across pending compensation");
        require(!chast::recover_display_driver_lifecycle_store(chast::display_driver_lifecycle_pending_path(), &f.error, true,
            [&] { ++scans; return f.stopped; }) && !scans, "administrator abandonment cannot cross the compensation record");
    }
    for (const std::string scenario : {"checksum", "sequence", "decision", "plan", "index", "chain", "phase", "source",
        "trailing", "oversized", "short-append", "flush-append", "hardlink", "untrusted-reopen", "inventory-padding"}) {
        std::printf("\ncompensation journal integrity %s\n", scenario.c_str());
        CompensationFixture f(500 + ++count);
        require(f.authorize(f.operation), "authorize journal integrity fixture");
        if (scenario == "short-append" || scenario == "flush-append") {
            short_store_write = scenario == "short-append"; fail_store_flush = scenario == "flush-append";
            const bool ok = f.step(Phase::AdapterIntent, 0);
            short_store_write = fail_store_flush = false;
            require(!ok && !chast::display_driver_compensation_disk_idle(), "failed append keeps a blocking recovery record");
            CloseHandle(f.compensation.value); f.compensation.value = nullptr;
            f.compensation.value = chast::open_display_driver_compensation_store(f.lifecycle.value, f.operation, &f.error);
            if (scenario == "short-append") require(f.compensation.value == INVALID_HANDLE_VALUE, "torn append is never repaired by truncation");
            else require(f.compensation.value != INVALID_HANDLE_VALUE && !f.step(Phase::AdapterIntent, 0),
                "an intact intent after flush failure is inspectable but cannot be replayed");
            continue;
        }
        require(f.step(Phase::AdapterIntent, 0), "create a second frame for integrity validation");
        if (scenario == "source") {
            auto changed = std::make_unique<chast::Frame>();
            uint64_t frames = 0;
            require(chast::read_all(f.lifecycle.value, *changed, frames, &f.error), "read original lifecycle before replacement injection");
            changed->phase = LifecyclePhase::RemoveIntent;
            require(chast::append(f.lifecycle.value, *changed, frames + 1, &f.error), "inject a valid but different source lifecycle revision");
        } else if (scenario == "trailing" || scenario == "oversized") {
            LARGE_INTEGER offset{};
            offset.QuadPart = scenario == "trailing" ? 2 * sizeof(StoredFrame) + 1 :
                (chast::compensation_detail::kMaxFrames + 1) * sizeof(StoredFrame);
            require(SetFilePointerEx(f.compensation.value, offset, nullptr, FILE_BEGIN) && SetEndOfFile(f.compensation.value),
                "inject an incomplete or unbounded fixture journal");
        } else if (scenario == "hardlink") {
            require(CreateHardLinkW((f.directory.root + L"\\chast\\alias").c_str(),
                chast::display_driver_compensation_pending_path().c_str(), nullptr), "create a fixture-only journal alias");
        } else if (scenario != "untrusted-reopen") {
            auto changed = std::make_unique<StoredFrame>();
            LARGE_INTEGER offset{}; offset.QuadPart = sizeof(StoredFrame); DWORD bytes = 0;
            require(SetFilePointerEx(f.compensation.value, offset, nullptr, FILE_BEGIN) &&
                ReadFile(f.compensation.value, changed.get(), sizeof(*changed), &bytes, nullptr) && bytes == sizeof(*changed),
                "read second compensation frame for targeted corruption");
            if (scenario == "sequence") ++changed->sequence;
            if (scenario == "decision") changed->authorization.decision_id[0] = changed->authorization.decision_id[0] == 'a' ? 'b' : 'a';
            if (scenario == "plan") changed->adapter_mask = 1;
            if (scenario == "index") changed->adapter_index = 1;
            if (scenario == "chain") ++changed->previous_checksum;
            if (scenario == "phase") changed->phase = static_cast<Phase>(999);
            if (scenario == "inventory-padding") changed->inventory.monitor[0][100] = L'x';
            changed->checksum = chast::checksum(*changed) + (scenario == "checksum" ? 1 : 0);
            require(SetFilePointerEx(f.compensation.value, offset, nullptr, FILE_BEGIN) &&
                WriteFile(f.compensation.value, changed.get(), sizeof(*changed), &bytes, nullptr) && bytes == sizeof(*changed) &&
                FlushFileBuffers(f.compensation.value), "persist targeted fixture corruption");
        }
        CloseHandle(f.compensation.value); f.compensation.value = nullptr;
        deny_store_file = scenario == "untrusted-reopen";
        f.compensation.value = chast::open_display_driver_compensation_store(f.lifecycle.value, f.operation, &f.error);
        deny_store_file = false;
        require(f.compensation.value == INVALID_HANDLE_VALUE && !chast::display_driver_compensation_disk_idle(),
            "damaged, rebound or untrusted compensation cannot authorize further progress");
    }
    for (const std::string scenario : {"no-adapter-actions", "all-stopped", "sixteen"}) {
        CompensationFixture f(500 + ++count, scenario);
        if (scenario == "no-adapter-actions") f.observed.runtime = f.baseline.adapters;
        require(f.authorize(f.operation), "authorize boundary-sized adapter plans");
        if (scenario == "sixteen") for (uint32_t i = 0; i != 16; ++i) {
            require(f.step(Phase::AdapterIntent, i), "persist ordered intent at every supported adapter index");
            f.observed.runtime[i].status = DN_STARTED;
            require(f.step(Phase::AdapterDrained, i) && f.step(Phase::AdapterConfirmed, i),
                "confirm each supported adapter without overflowing the plan mask");
        }
        require(f.step(Phase::OutputsIntent) && f.step(Phase::OutputsDrained), "all adapter prerequisites permit output recovery");
        f.observed.inventory = f.inventory;
        require(f.step(Phase::OutputsConfirmed) && f.step(Phase::LayoutIntent) && f.step(Phase::LayoutDrained),
            "persist separate output and desktop stages for boundary plans");
        f.observed.topology = f.baseline.topology;
        require(f.step(Phase::LayoutConfirmed) && f.step(Phase::RollbackVerified), "complete boundary-sized recovery evidence");
        chast::DisplayDriverCompensationState saved;
        require(chast::load_display_driver_compensation_store(f.compensation.value, f.lifecycle.value, saved, &f.error) &&
            saved.sequence == (scenario == "sixteen" ? 56 : 8) &&
            saved.adapter_mask == (scenario == "sixteen" ? 65535u : 0u),
            "zero-action and maximum plans use only their bounded journal frames");
    }
    {
        ++count;
        StoreDirectory directory(500 + count);
        std::string error;
        auto lease = chast::DisplayChangeLease::topology_for_recovery(&error);
        require(lease != nullptr, "obtain a fixture topology reservation before publishing an orphan marker");
        Handle orphan; orphan.value = CreateFileW(chast::display_driver_compensation_pending_path().c_str(), GENERIC_WRITE, 0,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(orphan.value != INVALID_HANDLE_VALUE && !chast::display_driver_disk_idle(), "an orphan compensation marker blocks ordinary display changes");
        require(!lease->share_topology_for_driver_lifecycle(&error), "an old lifecycle reservation cannot bypass a compensation marker");
        chast::DisplayDriverEffectJournal install;
        require(chast::prepare_display_driver_effect(install, {chast::DisplayDriverAction::Install,
            driver_probe(chast::DisplayDriverAction::Install, false)}, &error), "prepare an isolated new-install request");
        require(chast::create_display_driver_store(chast::display_driver_pending_path(), install, &error) == INVALID_HANDLE_VALUE &&
            chast::create_display_driver_lifecycle_store(chast::display_driver_lifecycle_pending_path(),
                chast::new_display_driver_lifecycle_id(&error), driver_probe(chast::DisplayDriverAction::Stop, false), &error) == INVALID_HANDLE_VALUE,
            "orphan or damaged compensation cannot be bypassed by a new install or uninstall");
        unsigned scans = 0;
        auto observe = [&] { ++scans; return driver_probe(chast::DisplayDriverAction::Remove, true); };
        require(!chast::recover_display_driver_store(chast::display_driver_pending_path(), &error, observe) &&
            !chast::acknowledge_unchanged_unknown_display_driver_store(chast::display_driver_pending_path(), &error, observe) &&
            !chast::acknowledge_unknown_uninstall_driver_store(chast::display_driver_pending_path(), &error, observe) && !scans,
            "ordinary command recovery and both administrator acknowledgments respect compensation ownership");
    }
    std::printf("compensation durable journal scenarios: %u/%u PASS\n", count, count);
}
chast::DisplayAdapterExecutionResult execution_evidence(const std::string& kind = "submitted") {
    using Submission = chast::DisplayAdapterRestoreSubmission;
    chast::DisplayAdapterExecutionResult value{true, true, 0, true, {Submission::Submitted, 0, true, false}};
    if (kind == "failed") { value.request.submission = Submission::SubmissionFailed; value.request.system_error = ERROR_GEN_FAILURE; }
    if (kind == "failed-zero") value.request.submission = Submission::SubmissionFailed;
    if (kind == "restart") { value.request.submission = Submission::RestartRequired; value.request.restart_required = true; }
    if (kind == "unknown") value.request = {Submission::ResultUnknown, ERROR_ACCESS_DENIED, false, false};
    if (kind == "failed-unknown") value.request = {Submission::SubmissionFailed, ERROR_GEN_FAILURE, false, false};
    if (kind == "failed-restart") value.request = {Submission::SubmissionFailed, ERROR_GEN_FAILURE, true, true};
    if (kind == "refused") value.request = {Submission::NotSubmitted, ERROR_INVALID_DATA, false, false};
    if (kind == "missing-receipt" || kind == "worker-crash" || kind == "exit-unknown") {
        value.receipt_valid = false; value.request = {};
        if (kind == "worker-crash") value.worker_exit_code = 9;
        if (kind == "exit-unknown") value.worker_exit_known = false;
    }
    return value;
}
void compensation_result_store_tests() {
    using Phase = chast::DisplayDriverCompensationPhase;
    using Frame = chast::compensation_detail::CompensationFrame;
    using Submission = chast::DisplayAdapterRestoreSubmission;
    unsigned count = 0;
    for (const std::string kind : {"submitted", "failed", "failed-zero", "restart", "unknown", "failed-unknown", "failed-restart",
        "refused", "missing-receipt", "worker-crash", "exit-unknown", "missing", "bad-enum", "unknown-exit-code", "exit-with-receipt",
        "untrusted-request", "success-error", "success-unknown", "restart-unknown", "restart-missing", "unknown-flags", "refused-flags"}) {
        std::printf("\ncompensation durable result %s\n", kind.c_str());
        CompensationFixture f(1500 + ++count);
        require(f.authorize(f.operation) && f.step(Phase::AdapterIntent, 0), "persist a result fixture intent under its original decision");
        auto evidence = execution_evidence(kind);
        if (kind == "missing") evidence = {};
        if (kind == "bad-enum") evidence.request.submission = static_cast<Submission>(999);
        if (kind == "unknown-exit-code") evidence.worker_exit_known = false;
        if (kind == "exit-with-receipt") evidence.worker_exit_code = 3;
        if (kind == "untrusted-request") evidence.receipt_valid = false;
        if (kind == "success-error") evidence.request.system_error = ERROR_GEN_FAILURE;
        if (kind == "success-unknown") evidence.request.install_flags_known = false;
        if (kind == "restart-unknown") evidence.request = {Submission::SubmissionFailed, ERROR_GEN_FAILURE, false, true};
        if (kind == "restart-missing") evidence.request.submission = Submission::RestartRequired;
        if (kind == "unknown-flags") evidence.request.submission = Submission::ResultUnknown;
        if (kind == "refused-flags") evidence.request.submission = Submission::NotSubmitted;
        const bool valid = count <= 11;
        LARGE_INTEGER before{}, after{};
        require(GetFileSizeEx(f.compensation.value, &before), "read fixture size before recording result");
        require(chast::append_display_driver_compensation_store(f.compensation.value, f.lifecycle.value, Phase::AdapterDrained,
            0, f.observed, &f.error, &evidence) == valid, "only canonical, explicitly recorded execution results can accompany drain");
        require(GetFileSizeEx(f.compensation.value, &after) && after.QuadPart == before.QuadPart + (valid ? static_cast<LONGLONG>(sizeof(Frame)) : 0),
            "invalid result evidence does not append or replace any journal bytes");
        if (!valid) continue;
        CloseHandle(f.compensation.value);
        f.compensation.value = chast::open_display_driver_compensation_store(f.lifecycle.value, f.operation, &f.error);
        chast::DisplayDriverCompensationState saved;
        require(f.compensation.value != INVALID_HANDLE_VALUE &&
            chast::load_display_driver_compensation_store(f.compensation.value, f.lifecycle.value, saved, &f.error) && saved.journal_version == 3,
            "reopen reads CDC3 execution evidence from the durable frame chain");
        chast::compensation_detail::ExecutionFields expected{}, actual{};
        require(chast::compensation_detail::pack_execution(evidence, expected) &&
            chast::compensation_detail::pack_execution(saved.execution, actual) && !std::memcmp(&expected, &actual, sizeof(expected)),
            "worker exit, receipt trust, submission, error and restart evidence survive close and reopen exactly");
        const bool confirmable = kind == "submitted" || kind == "failed" || kind == "failed-zero";
        f.observed.runtime[0].status = DN_STARTED;
        require(f.step(Phase::AdapterConfirmed, 0) == confirmable,
            "current running state cannot bypass missing/refused/unknown/restart request evidence");
        if (confirmable) {
            require(chast::load_display_driver_compensation_store(f.compensation.value, f.lifecycle.value, saved, &f.error) &&
                chast::compensation_detail::pack_execution(saved.execution, actual) && !std::memcmp(&expected, &actual, sizeof(expected)),
                "confirmation retains the exact drained request result including a failed request's OS error");
            require(f.step(Phase::AdapterIntent, 2) && chast::load_display_driver_compensation_store(f.compensation.value,
                f.lifecycle.value, saved, &f.error) && !saved.execution.recorded,
                "the next adapter starts with no inherited result from the previous request");
        }
    }
    for (const std::string kind : {"no-evidence", "early-evidence", "changed-evidence", "bool", "restart", "missing", "changed-confirm",
        "reserved", "mixed-version", "short-drain", "flush-drain"}) {
        std::printf("\ncompensation result integrity %s\n", kind.c_str());
        CompensationFixture f(1500 + ++count);
        require(f.authorize(f.operation), "authorize a result integrity fixture");
        auto evidence = execution_evidence();
        if (kind == "early-evidence") {
            require(!chast::append_display_driver_compensation_store(f.compensation.value, f.lifecycle.value,
                Phase::AdapterIntent, 0, f.observed, &f.error, &evidence), "a request result cannot be published before process drain");
            continue;
        }
        require(f.step(Phase::AdapterIntent, 0), "persist the result integrity intent");
        if (kind == "no-evidence") {
            require(!chast::append_display_driver_compensation_store(f.compensation.value, f.lifecycle.value,
                Phase::AdapterDrained, 0, f.observed, &f.error), "CDC2 cannot silently create an evidence-free drain");
            continue;
        }
        fail_store_flush = kind == "flush-drain"; short_store_write = kind == "short-drain";
        const bool written = f.step(Phase::AdapterDrained, 0);
        fail_store_flush = short_store_write = false;
        require(written == (kind != "flush-drain" && kind != "short-drain"), "result persistence respects flush and short-write failures");
        if (kind == "changed-evidence") {
            f.observed.runtime[0].status = DN_STARTED;
            require(!chast::append_display_driver_compensation_store(f.compensation.value, f.lifecycle.value,
                Phase::AdapterConfirmed, 0, f.observed, &f.error, &evidence), "confirmation cannot replace the original request receipt");
            continue;
        }
        if (kind != "short-drain" && kind != "flush-drain") {
            if (kind == "changed-confirm") {
                f.observed.runtime[0].status = DN_STARTED;
                require(f.step(Phase::AdapterConfirmed, 0), "publish confirmation before injecting a changed receipt");
            }
            Frame changed{}; DWORD bytes = 0; LARGE_INTEGER offset{};
            offset.QuadPart = (kind == "changed-confirm" ? 3 : 2) * sizeof(Frame);
            require(SetFilePointerEx(f.compensation.value, offset, nullptr, FILE_BEGIN) &&
                ReadFile(f.compensation.value, &changed, sizeof(changed), &bytes, nullptr) && bytes == sizeof(changed), "read only fixture frame for corruption");
            if (kind == "bool") changed.execution.flags_known = 2;
            if (kind == "restart") changed.execution.restart = 1;
            if (kind == "missing") changed.execution = {};
            if (kind == "changed-confirm") { changed.execution.submission = UINT(Submission::SubmissionFailed); changed.execution.system_error = ERROR_GEN_FAILURE; }
            if (kind == "reserved") changed.reserved = 1;
            if (kind == "mixed-version") { changed.magic = chast::compensation_detail::kCompensationMagicV1; changed.bytes = sizeof(chast::compensation_detail::CompensationFrameV1); }
            changed.checksum = chast::compensation_detail::frame_checksum(changed);
            require(SetFilePointerEx(f.compensation.value, offset, nullptr, FILE_BEGIN) &&
                WriteFile(f.compensation.value, &changed, sizeof(changed), &bytes, nullptr) && bytes == sizeof(changed) && FlushFileBuffers(f.compensation.value),
                "persist semantically invalid evidence with a correctly recomputed checksum");
        }
        CloseHandle(f.compensation.value);
        f.compensation.value = chast::open_display_driver_compensation_store(f.lifecycle.value, f.operation, &f.error);
        require((f.compensation.value != INVALID_HANDLE_VALUE) == (kind == "flush-drain") && !chast::display_driver_compensation_disk_idle(),
            "only an intact flushed-result candidate can reopen; malformed evidence remains blocking and is never truncated");
        if (kind == "flush-drain") require(!f.step(Phase::AdapterIntent, 0), "a flush failure never permits replay of the completed request");
    }
    std::printf("compensation result persistence scenarios: %u/%u PASS\n", count, count);
}
void convert_fixture_to_cdc1(CompensationFixture& f) {
    using Frame = chast::compensation_detail::CompensationFrame;
    using Old = chast::compensation_detail::CompensationFrameV1;
    LARGE_INTEGER size{}, start{}; DWORD bytes = 0;
    require(GetFileSizeEx(f.compensation.value, &size) && size.QuadPart % sizeof(Frame) == 0 &&
        SetFilePointerEx(f.compensation.value, start, nullptr, FILE_BEGIN), "read only the isolated new-format fixture for legacy conversion");
    std::vector<Old> converted;
    for (LONGLONG offset = 0; offset < size.QuadPart; offset += sizeof(Frame)) {
        Frame frame{};
        require(ReadFile(f.compensation.value, &frame, sizeof(frame), &bytes, nullptr) && bytes == sizeof(frame), "read bounded fixture frame");
        Old old{}; std::memcpy(&old, &frame, offsetof(Old, checksum));
        old.magic = chast::compensation_detail::kCompensationMagicV1; old.bytes = sizeof(old);
        old.previous_checksum = converted.empty() ? 0 : converted.back().checksum;
        old.checksum = chast::checksum(old); converted.push_back(old);
    }
    require(SetFilePointerEx(f.compensation.value, start, nullptr, FILE_BEGIN), "rewind isolated compatibility fixture");
    for (const auto& old : converted)
        require(WriteFile(f.compensation.value, &old, sizeof(old), &bytes, nullptr) && bytes == sizeof(old), "write historical CDC1 byte layout");
    require(SetEndOfFile(f.compensation.value) && FlushFileBuffers(f.compensation.value), "finish only the generated legacy fixture");
}
void compensation_result_reopen_tests() {
    using Phase = chast::DisplayDriverCompensationPhase;
    using Session = chast::DisplayDriverCompensationSession;
    unsigned count = 0;
    for (const std::string kind : {"submitted", "failed", "restart", "unknown", "failed-unknown", "failed-restart", "refused",
        "missing-receipt", "worker-crash", "exit-unknown", "late", "no-effect", "unknown-intent", "already-confirmed",
        "external-start", "owner-change", "scan-failure", "runtime-change", "desktop-locked", "pending-desktop", "boot-change",
        "confirm-short", "confirm-flush"}) {
        std::printf("\ncompensation effect-only reopen %s\n", kind.c_str());
        CompensationPreparationFixture f(1600 + ++count);
        require(f.source.authorize(f.source.operation) && f.source.step(Phase::AdapterIntent, 0), "create a bound action before the original owner disappears");
        const auto evidence = execution_evidence(kind);
        if (kind != "unknown-intent") require(chast::append_display_driver_compensation_store(f.source.compensation.value,
            f.source.lifecycle.value, Phase::AdapterDrained, 0, f.source.observed, &f.source.error, &evidence), "persist real result fields before close");
        if (kind == "already-confirmed") {
            f.source.observed.runtime[0].status = DN_STARTED;
            require(f.source.step(Phase::AdapterConfirmed, 0), "record an already confirmed adapter");
        }
        session_readers.observed = f.source.observed;
        f.release_source();
        adapter_boundary = {};
        const auto launches = custody_launch_attempts;
        auto session = Session::prepare(f.source.operation, &f.source.error);
        require(session != nullptr && session_package_locked(), "new preparation reacquires all journal/package/display capabilities");
        if (kind != "no-effect" && kind != "late") session_readers.observed.runtime[0].status = DN_STARTED;
        if (kind == "external-start") session_readers.observed.runtime[2].status = DN_STARTED;
        if (kind == "owner-change" || kind == "scan-failure" || kind == "runtime-change" || kind == "desktop-locked" || kind == "pending-desktop") session_readers.failure = kind;
        if (kind == "boot-change") ++compensation_live_context.boot_id;
        if (kind == "late") {
            require(!session->confirm_drained_adapter(&f.source.error), "missing effect preserves the persisted result without a new worker");
            session_readers.observed.runtime[0].status = DN_STARTED;
        }
        short_store_write = kind == "confirm-short"; fail_store_flush = kind == "confirm-flush";
        const bool done = session->confirm_drained_adapter(&f.source.error);
        short_store_write = fail_store_flush = false;
        const bool expected = kind == "submitted" || kind == "failed" || kind == "late";
        require(done == expected && (done || !f.source.error.empty()), "effect-only recovery confirms only eligible trusted requests with fresh stable effects");
        if (kind == "restart" || kind == "failed-restart") require(f.source.error.find("requires restart") != std::string::npos, "restart obligation has a distinct durable diagnostic");
        if (kind == "unknown" || kind == "failed-unknown") require(f.source.error.find("restart requirement is unknown") != std::string::npos, "unknown restart evidence has a distinct durable diagnostic");
        chast::DisplayDriverCompensationState saved;
        const bool loaded = session->load_record(saved, &f.source.error);
        require(loaded == (kind != "confirm-short"), "torn confirmation remains unreadable instead of being repaired");
        if (loaded) {
            const auto phase = expected || kind == "confirm-flush" || kind == "already-confirmed" ? Phase::AdapterConfirmed :
                kind == "unknown-intent" ? Phase::AdapterIntent : Phase::AdapterDrained;
            require(saved.phase == phase && !chast::display_driver_compensation_disk_idle(), "reopen observation only advances the proven adapter, never the overall rollback");
            if (expected) require(!session->confirm_drained_adapter(&f.source.error), "an already confirmed result is never appended or executed twice");
        }
        require(custody_launch_attempts == launches && !adapter_boundary.created && !adapter_boundary.submitted,
            "every reopen path performs zero device calls and launches zero workers");
    }
    for (const std::string phase : {"authorized", "intent", "drained", "confirmed"}) {
        std::printf("\ncompensation legacy reopen %s\n", phase.c_str());
        CompensationPreparationFixture f(1600 + ++count);
        require(f.source.authorize(f.source.operation), "create an isolated legacy authorization fixture");
        if (phase != "authorized") require(f.source.step(Phase::AdapterIntent, 0), "legacy intent fixture");
        if (phase == "drained" || phase == "confirmed") require(f.source.step(Phase::AdapterDrained, 0), "legacy drain fixture");
        if (phase == "confirmed") {
            f.source.observed.runtime[0].status = DN_STARTED;
            require(f.source.step(Phase::AdapterConfirmed, 0), "legacy confirmed fixture");
        }
        convert_fixture_to_cdc1(f.source);
        LARGE_INTEGER before{}, after{};
        require(GetFileSizeEx(f.source.compensation.value, &before) && !f.source.step(Phase::AdapterIntent, 2) &&
            GetFileSizeEx(f.source.compensation.value, &after) && before.QuadPart == after.QuadPart, "legacy bytes cannot be appended or upgraded to execution authority");
        session_readers.observed = f.source.observed; f.release_source();
        const auto launches = custody_launch_attempts;
        auto session = Session::prepare(f.source.operation, &f.source.error);
        chast::DisplayDriverCompensationState saved;
        require(session && session->load_record(saved, &f.source.error) && saved.journal_version == 1 && !saved.execution.recorded,
            "historical CDC1 authorization, intent, drain and confirmation remain readable without fabricated results");
        uint32_t next = UINT32_MAX;
        require(!chast::next_display_driver_compensation_adapter(saved, next, &f.source.error) &&
            !session->restore_next_adapter(&f.source.error) && !session->confirm_drained_adapter(&f.source.error) && custody_launch_attempts == launches,
            "legacy recovery cannot submit new actions or infer an unknown restart requirement");
    }
    std::printf("compensation result reopen scenarios: %u/%u PASS\n", count, count);
}
void layout_restore_tests() {
    using Phase = chast::DisplayDriverCompensationPhase;
    using Submission = chast::DisplayLayoutRestoreSubmission;
    unsigned count = 0;
    for (const std::string kind : {"valid", "inactive-defaults", "alternate-route", "validation-mutates", "already", "headless", "submit-failed",
        "legacy", "operation", "decision", "phase", "sequence", "index", "actor", "not-admin", "boot", "desktop-locked",
        "read-failed", "missing-monitor", "replaced-monitor", "stopped", "restart", "problem", "owner", "digest", "physical-moved",
        "external-active", "priority", "late-observation", "late-boot", "query-failed", "query-oversized", "route-missing", "unavailable",
        "route-duplicate", "source-route", "target-route", "active-mismatch", "identity-failed", "interface", "instance", "adapter-failed",
        "stopped-adapter", "external-adapter", "physical-owned", "validation-failed", "validation-context", "late-route", "late-identity",
        "active-query-mode", "late-active-mode", "active-query-extra"}) {
        std::printf("\nexact layout request %s\n", kind.c_str());
        CompensationPreparationFixture f(1800 + ++count, kind == "headless" ? "layout-headless" : "layout");
        f.source.observed.runtime = f.source.baseline.adapters;
        f.source.observed.inventory = f.source.inventory;
        if (kind == "already") f.source.observed.topology = f.source.baseline.topology;
        require(f.source.authorize(f.source.operation) && f.source.step(Phase::OutputsIntent) && f.source.step(Phase::OutputsDrained) &&
            f.source.step(Phase::OutputsConfirmed) && f.source.step(Phase::LayoutIntent), "persist an exact layout intent only after all original adapters and output identities are present");
        chast::DisplayDriverLifecycleState original;
        chast::DisplayDriverCompensationState intent;
        require(chast::load_display_driver_lifecycle_store(f.source.lifecycle.value, original, &f.source.error) &&
            chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, intent, &f.source.error),
            "load immutable original layout and the separately authorized layout action");
        const auto prior = intent;
        layout_boundary = {}; layout_boundary.fault = kind; layout_boundary.runtime = original.restore_baseline.adapters;
        require(chast::decode_display_uninstall_topology(original.restore_baseline.topology, layout_boundary.wanted, &f.source.error), "decode original layout for bounded OS substitutes");
        layout_boundary.all = layout_boundary.wanted.layout;
        if (layout_boundary.all.paths.size() > 1) {
            auto& path = layout_boundary.all.paths[1]; path.flags = 0;
            path.sourceInfo.modeInfoIdx = path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
            if (kind == "inactive-defaults") { path.targetInfo.rotation = {}; path.targetInfo.scaling = {}; path.targetInfo.refreshRate = {}; }
            if (kind == "alternate-route") { auto alternative = path; alternative.sourceInfo.id += 100; layout_boundary.all.paths.push_back(alternative); }
            if (kind == "route-missing") layout_boundary.all.paths.pop_back();
            if (kind == "unavailable") path.targetInfo.targetAvailable = FALSE;
            if (kind == "route-duplicate") layout_boundary.all.paths.push_back(path);
            if (kind == "source-route") ++path.sourceInfo.id;
            if (kind == "target-route") ++path.targetInfo.id;
            if (kind == "active-mismatch") path.flags = DISPLAYCONFIG_PATH_ACTIVE;
        }
        if (kind == "legacy") intent.journal_version = 1;
        if (kind == "operation") intent.operation_id[0] = intent.operation_id[0] == 'a' ? 'b' : 'a';
        if (kind == "decision") intent.authorization.decision_id.clear();
        if (kind == "phase") intent.phase = Phase::OutputsConfirmed;
        if (kind == "sequence") intent.sequence = 1;
        if (kind == "index") intent.adapter_index = 0;
        if (kind == "actor") intent.authorization.actor_sid = "S-1-5-21-9-8-7-1001";
        if (kind == "boot") ++compensation_live_context.boot_id;
        if (kind == "desktop-locked") session_readers.failure = kind;
        deny_compensation_administrator = kind == "not-admin";
        unsigned reads = 0;
        auto result = chast::submit_display_driver_layout_restore(original, intent, [&](auto& value, std::string*) {
            ++reads; value = prior.observation;
            if (kind == "read-failed") return false;
            if (kind == "missing-monitor") { value.inventory.monitor_instances.clear(); value.inventory.active_monitors = 0; }
            if (kind == "replaced-monitor") value.inventory.monitor_instances[0] = L"monitor\\replacement";
            if (kind == "stopped") value.runtime[0].status = 0;
            if (kind == "restart") value.runtime[0].status |= DN_NEED_RESTART;
            if (kind == "problem") { value.runtime[0].status |= DN_HAS_PROBLEM; value.runtime[0].problem = 22; }
            if (kind == "owner") value.ownership.transaction_id = std::string(32, 'f');
            if (kind == "digest") value.verified_package_sha256 = std::string(64, 'f');
            if (kind == "late-observation" && reads == 2) value.ownership.last_error = "changed";
            if (kind == "late-boot" && reads == 2) ++compensation_live_context.boot_id;
            if (kind == "physical-moved" || kind == "external-active" || kind == "priority") {
                auto desktop = kind == "priority" ? layout_boundary.wanted : select_uninstall_outputs(layout_boundary.wanted, {0});
                if (kind == "physical-moved") ++desktop.layout.modes[0].sourceMode.position.x;
                if (kind == "external-active") desktop.instances[0] = L"monitor\\external";
                if (kind == "priority") {
                    std::reverse(desktop.layout.paths.begin(), desktop.layout.paths.end());
                    std::reverse(desktop.instances.begin(), desktop.instances.end()); std::reverse(desktop.interfaces.begin(), desktop.interfaces.end());
                }
                require(chast::encode_display_uninstall_topology(desktop, value.topology, nullptr), "encode changed external desktop test evidence");
            }
            return true;
        }, &f.source.error);
        deny_compensation_administrator = false;
        const bool submitted = kind == "valid" || kind == "inactive-defaults" || kind == "alternate-route" || kind == "validation-mutates";
        const bool already = kind == "already" || kind == "headless";
        const auto expected = submitted ? Submission::Submitted : already ? Submission::AlreadyRestored :
            kind == "submit-failed" ? Submission::SubmissionFailed : Submission::NotSubmitted;
        if (result.submission != expected) std::printf("layout actual=%u expected=%u error=%s\n", UINT(result.submission), UINT(expected), f.source.error.c_str());
        require(result.submission == expected && ((submitted || already) ? f.source.error.empty() : !f.source.error.empty()),
            "exact layout submission distinguishes refusal, no-op, attempted success and attempted failure");
        require(layout_boundary.submissions == (submitted || kind == "submit-failed" ? 1u : 0u) &&
            (!already || !layout_boundary.validations && !layout_boundary.queries), "only missing original outputs receive one exact write; no automatic retry or headless empty write");
        if (kind == "submit-failed" || kind == "validation-failed") require(result.system_error != ERROR_SUCCESS,
            "layout validation/submission errors are retained separately from effects");
        chast::DisplayDriverCompensationState saved;
        require(chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, saved, &f.source.error) &&
            saved.sequence == prior.sequence && saved.phase == Phase::LayoutIntent, "synchronous layout backend never fabricates drain, confirmation or whole rollback");
    }
    std::printf("exact layout submission scenarios: %u/%u PASS\n", count, count);
}
void layout_restore_effect_tests() {
    using Phase = chast::DisplayDriverCompensationPhase;
    unsigned count = 0;
    for (bool layout : {false, true}) for (const std::string kind : {"valid", "inactive-output", "missing-output", "replaced-output",
        "operation", "legacy", "phase", "actor", "sequence", "stopped", "restart", "external-start", "owner", "digest", "physical-moved",
        "read-failed", "unstable", "late-boot", "desktop-locked", "priority"}) {
        std::printf("\noutput/layout effect %d %s\n", layout, kind.c_str());
        CompensationPreparationFixture f(1900 + ++count, "layout");
        f.source.observed.runtime = f.source.baseline.adapters;
        f.source.observed.inventory = f.source.inventory;
        require(f.source.authorize(f.source.operation) && f.source.step(Phase::OutputsIntent) && f.source.step(Phase::OutputsDrained),
            "prepare an independently drained output fixture");
        if (layout) require(f.source.step(Phase::OutputsConfirmed) && f.source.step(Phase::LayoutIntent) && f.source.step(Phase::LayoutDrained),
            "layout effect requires separate intent and drain after original output identity confirmation");
        chast::DisplayDriverLifecycleState original; chast::DisplayDriverCompensationState drained;
        require(chast::load_display_driver_lifecycle_store(f.source.lifecycle.value, original, &f.source.error) &&
            chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, drained, &f.source.error), "load exact effect boundary");
        const auto prior = drained;
        if (kind == "operation") drained.operation_id.clear();
        if (kind == "legacy") drained.journal_version = 1;
        if (kind == "phase") drained.phase = Phase::Authorized;
        if (kind == "actor") drained.authorization.actor_sid.clear();
        if (kind == "sequence") drained.sequence = 1;
        unsigned reads = 0;
        layout_boundary = {}; adapter_boundary = {};
        chast::DisplayDriverCompensationObservation accepted;
        accepted.topology = original.restore_baseline.topology;
        const auto observe = layout ? chast::observe_display_driver_layout_restored : chast::observe_display_driver_outputs_restored;
        const bool ok = observe(original, drained, [&](auto& value, std::string*) {
            ++reads; value = prior.observation;
            if (kind != "inactive-output") value.topology = original.restore_baseline.topology;
            if (kind == "missing-output") { value.inventory.monitor_instances.clear(); value.inventory.active_monitors = 0; }
            if (kind == "replaced-output") value.inventory.monitor_instances[0] = L"monitor\\replacement";
            if (kind == "stopped") value.runtime[0].status = 0;
            if (kind == "restart") value.runtime[0].status |= DN_NEED_RESTART;
            if (kind == "external-start") value.runtime[1].status = DN_STARTED;
            if (kind == "owner") value.ownership.transaction_id = std::string(32, 'f');
            if (kind == "digest") value.verified_package_sha256 = std::string(64, 'f');
            if (kind == "read-failed") return false;
            if (kind == "unstable" && reads == 2) value.ownership.last_error = "changed";
            if (kind == "late-boot" && reads == 2) ++compensation_live_context.boot_id;
            if (kind == "desktop-locked" && reads == 2) session_readers.failure = kind;
            if (kind == "physical-moved" || kind == "priority") {
                chast::DisplayUninstallTopology desktop;
                require(chast::decode_display_uninstall_topology(value.topology, desktop, nullptr), "decode exact effect fixture");
                if (kind == "physical-moved") ++desktop.layout.modes[0].sourceMode.position.x;
                else { std::reverse(desktop.layout.paths.begin(), desktop.layout.paths.end()); std::reverse(desktop.instances.begin(), desktop.instances.end()); std::reverse(desktop.interfaces.begin(), desktop.interfaces.end()); }
                require(chast::encode_display_uninstall_topology(desktop, value.topology, nullptr), "encode a changed effect fixture");
            }
            return true;
        }, accepted, &f.source.error);
        require(ok == (kind == "valid" || (!layout && kind == "inactive-output")) && (ok ? reads == 2 : accepted.topology.empty() && !f.source.error.empty()),
            "PnP output existence and complete active layout remain independent freshly observed effects");
        require(!layout_boundary.validations && !layout_boundary.submissions && !adapter_boundary.submitted,
            "output/layout effect observation never creates a device request or a display write");
        chast::DisplayDriverCompensationState saved;
        require(chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, saved, &f.source.error) &&
            saved.sequence == prior.sequence && saved.phase == prior.phase, "effect-only backend does not advance the durable phase or retire the transaction");
    }
    std::printf("output/layout effect scenarios: %u/%u PASS\n", count, count);
}
void compensation_context_tests() {
    using Phase = chast::DisplayDriverCompensationPhase;
    unsigned count = 0;
    for (const std::string scenario : {"boot-changed", "session-changed", "login-changed", "owner-changed",
        "missing-boot", "read-failed", "late-boot-changed", "late-login-changed", "late-read-failed"}) {
        for (const bool continuation : {false, true}) {
            std::printf("\ncompensation current context %s %s\n", scenario.c_str(), continuation ? "continuation" : "authorization");
            CompensationFixture f(700 + ++count);
            if (continuation) require(f.authorize(f.operation) && f.step(Phase::AdapterIntent, 0),
                "persist an unknown action under the original live context");
            unsigned reads = 0;
            compensation_context_reader = [&](auto& context, std::string* error) {
                context = compensation_live_context; ++reads;
                if (scenario.starts_with("late-") && reads == 1) return true;
                if (scenario == "read-failed" || scenario == "late-read-failed") {
                    if (error) *error = "injected context lookup failure";
                    return false;
                }
                if (scenario == "boot-changed" || scenario == "late-boot-changed") ++context.boot_id;
                if (scenario == "login-changed" || scenario == "late-login-changed") ++context.authentication_id;
                if (scenario == "session-changed") ++context.session_id;
                if (scenario == "owner-changed") context.owner_sid = "S-1-5-21-9-8-7-1001";
                if (scenario == "missing-boot") { context.boot_id = 0; context.has_boot_id = false; }
                return true;
            };
            if (!continuation) {
                require(!f.authorize(f.operation) && !f.error.empty() && chast::display_driver_compensation_disk_idle(),
                    "cached original observations cannot authorize a different or unavailable live context");
            } else {
                LARGE_INTEGER before{}, after{};
                require(GetFileSizeEx(f.compensation.value, &before) && !f.step(Phase::AdapterDrained, 0) &&
                    !f.error.empty() && GetFileSizeEx(f.compensation.value, &after) && before.QuadPart == after.QuadPart,
                    "live context changes refuse continuation without altering the existing intent");
                chast::DisplayDriverCompensationState saved;
                require(chast::load_display_driver_compensation_store(f.compensation.value, f.lifecycle.value, saved, &f.error) &&
                    saved.phase == Phase::AdapterIntent && saved.sequence == 2,
                    "historical evidence remains readable without granting current execution authority");
                CloseHandle(f.compensation.value); f.compensation.value = nullptr;
                reads = 0;
                f.compensation.value = chast::open_display_driver_compensation_store(f.lifecycle.value, f.operation, &f.error);
                require(f.compensation.value == INVALID_HANDLE_VALUE && !f.error.empty(),
                    "a new writer must revalidate the actual live context before owning compensation");
                compensation_context_reader = {};
                f.compensation.value = chast::open_display_driver_compensation_store(f.lifecycle.value, f.operation, &f.error);
                require(f.compensation.value != INVALID_HANDLE_VALUE && !f.step(Phase::AdapterIntent, 0),
                    "reacquiring under matching context still cannot replay the unknown action");
            }
        }
    }
    {
        ++count;
        CompensationFixture f(700 + count, "legacy-context");
        // Construct the valid earlier CDC1 format as a byte fixture. Production
        // authorization now rejects this source rather than inventing boot data.
        auto source = std::make_unique<chast::Frame>(); uint64_t source_count = 0;
        require(chast::read_all(f.lifecycle.value, *source, source_count, &f.error), "read legacy-context source for compatibility fixture");
        auto frame = std::make_unique<chast::compensation_detail::CompensationFrame>();
        frame->sequence = 1; frame->lifecycle_checksum = source->checksum; frame->adapter_mask = 5;
        std::copy(f.operation.begin(), f.operation.end(), frame->operation_id);
        chast::DisplayDriverLifecycleAcknowledgment actor;
        require(chast::make_ack(actor, &f.error) && chast::pack_audit(actor, frame->authorization) &&
            chast::compensation_detail::encode_observation(f.observed, *frame, &f.error), "encode old CDC1 evidence without a boot counter");
        frame->checksum = chast::checksum(*frame);
        f.compensation.value = CreateFileW(chast::display_driver_compensation_pending_path().c_str(),
            GENERIC_READ | GENERIC_WRITE | READ_CONTROL, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(f.compensation.value != INVALID_HANDLE_VALUE &&
            chast::compensation_detail::write_compensation(f.compensation.value, *frame, &f.error), "write byte-format legacy compensation fixture");
        chast::DisplayDriverCompensationState saved;
        require(chast::load_display_driver_compensation_store(f.compensation.value, f.lifecycle.value, saved, &f.error) &&
            saved.phase == Phase::Authorized && !f.step(Phase::AdapterIntent, 0),
            "legacy authorized records stay readable but cannot acquire missing boot evidence by appending");
        CloseHandle(f.compensation.value); f.compensation.value = nullptr;
        f.compensation.value = chast::open_display_driver_compensation_store(f.lifecycle.value, f.operation, &f.error);
        require(f.compensation.value == INVALID_HANDLE_VALUE && !chast::display_driver_compensation_disk_idle(),
            "old compensation records cannot be reopened for continuation and retain their pending marker");
    }
    {
        ++count;
        // Read-only integration smoke check; no elevation, registry writes,
        // display query or real ProgramData access is performed here.
        chast::DisplayUninstallDesktopContext first, second;
        std::string error;
        if (chast::read_display_uninstall_context(first, &error)) {
            require(first.has_boot_id && !first.owner_sid.empty() && first.authentication_id &&
                chast::read_display_uninstall_context(second, &error) && first == second,
                "live token and documented boot-counter reads are stable on this machine");
        } else {
            require(!first.has_boot_id && first.owner_sid.empty() && !first.authentication_id && !error.empty(),
                "unavailable live boot evidence publishes no partial identity and explains the refusal");
            std::printf("live boot-context positive smoke check unavailable; no fallback evidence substituted\n");
        }
    }
    std::printf("compensation live context scenarios: %u/%u PASS\n", count, count);
}
void restore_baseline_tests() {
    using chast::DisplayDriverAction;
    using chast::DisplayDriverLifecyclePhase;
    using Class = chast::DisplayDriverCompensationClass;
    auto inventory = driver_probe(DisplayDriverAction::Stop, false);
    inventory.adapter_instances.push_back(L"root\\usbmmidd\\test2");
    auto stopped_inventory = inventory;
    stopped_inventory.monitor_instances.clear(); stopped_inventory.active_monitors = 0;
    chast::VirtualDisplayInstallRecord ownership;
    ownership.package_version = "test-package";
    ownership.package_sha256 = std::string(64, 'a');
    ownership.transaction_id = std::string(32, 'b');
    ownership.installed_at = "2026-11-29T00:00:00Z";
    chast::DisplayDriverRestoreBaseline expected;
    expected.adapters = {{inventory.adapter_instances[0], DN_STARTED, 0}, {inventory.adapter_instances[1], 0, 0}};
    expected.package_sha256 = ownership.package_sha256;
    expected.ownership_json = chast::virtual_display_install_json(ownership);
    require(chast::encode_display_uninstall_topology(uninstall_desktop_fixture(), expected.topology, nullptr),
        "prepare the original physical and virtual desktop baseline");
    unsigned index = 100;
    for (const std::string scenario : {"valid", "runtime-error", "partial-runtime", "runtime-change",
             "inventory-change", "ownership-change", "unowned", "owner-unreadable", "package-change", "legacy-owner",
             "topology-failed", "topology-changed", "topology-corrupt"}) {
        unsigned scans = 0, runtimes = 0, owners = 0, topologies = 0;
        chast::VirtualDisplayProbe captured_inventory;
        chast::DisplayDriverRestoreBaseline captured;
        std::string error;
        const bool ok = chast::capture_display_driver_restore_baseline(ownership.package_sha256,
            captured_inventory, captured, &error,
            [&] {
                ++scans; auto observed = inventory;
                if (scenario == "inventory-change" && scans == 2) observed.scan_error = "changed during capture";
                return observed;
            },
            [&](const auto& ids, auto& states, std::string*) {
                ++runtimes;
                require(ids == inventory.adapter_instances, "baseline capture queries only the exact original instances");
                states = expected.adapters;
                if (scenario == "runtime-error") return false;
                if (scenario == "partial-runtime") states.pop_back();
                if (scenario == "runtime-change" && runtimes == 2) states[0].status = 0;
                return true;
            },
            [&](chast::VirtualDisplayInstallRecord* record) {
                ++owners; *record = ownership;
                if (scenario == "owner-unreadable") return false;
                if (scenario == "ownership-change" && owners == 2) record->transaction_id = std::string(32, 'c');
                if (scenario == "unowned") record->owned = false;
                if (scenario == "package-change") record->package_sha256 = std::string(64, 'c');
                if (scenario == "legacy-owner") record->transaction_id.clear();
                return true;
            },
            [&](auto& bytes, std::string* detail) {
                ++topologies; auto desktop = uninstall_desktop_fixture();
                if (scenario == "topology-changed" && topologies == 2) desktop.layout.modes[0].sourceMode.position.x = 1;
                if (!chast::encode_display_uninstall_topology(desktop, bytes, detail)) return false;
                if (scenario == "topology-corrupt") bytes[0] ^= 1;
                return scenario != "topology-failed";
            });
        require(ok == (scenario == "valid"), "capture accepts only stable complete runtime and owned-package evidence");
        if (ok) require(scans == 2 && runtimes == 2 && owners == 2 && topologies == 2 && captured.adapters == expected.adapters &&
                captured.topology == expected.topology &&
                captured.ownership_json == expected.ownership_json &&
                chast::same_virtual_display_inventory(captured_inventory, inventory),
            "capture preserves running and originally stopped adapters without inventing an action");
        else require(!captured_inventory.platform_supported && captured.adapters.empty() && captured.ownership_json.empty(),
            "failed snapshot publishes no partial recovery basis");
    }
    for (const std::string scenario : {"roundtrip", "immutable", "corrupt", "missing", "torn", "flush", "desktop-immutable"}) {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_lifecycle_pending_path();
        std::string error;
        Handle file;
        short_store_write = scenario == "torn"; fail_store_flush = scenario == "flush";
        file.value = chast::create_display_driver_lifecycle_store(path,
            chast::new_display_driver_lifecycle_id(&error), inventory, &error,
            scenario == "missing" ? nullptr : &expected);
        short_store_write = false; fail_store_flush = false;
        if (scenario == "torn" || scenario == "flush") {
            require(file.value == INVALID_HANDLE_VALUE && chast::display_driver_disk_idle() &&
                GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES,
                "failed snapshot persistence leaves the final pending name unpublished");
            continue;
        }
        require(file.value != INVALID_HANDLE_VALUE, "create CDL3 restore-baseline journal");
        chast::DisplayDriverLifecycleState restored;
        require(chast::load_display_driver_lifecycle_store(file.value, restored, &error) &&
            restored.has_restore_baseline == (scenario != "missing"), "CDL3 explicitly distinguishes available and absent recovery evidence");
        if (scenario == "missing") continue;
        require(restored.restore_baseline.adapters == expected.adapters &&
            restored.restore_baseline.ownership_json == expected.ownership_json &&
            restored.restore_baseline.package_sha256 == expected.package_sha256 && restored.restore_baseline.topology == expected.topology,
            "fresh load preserves original runtime, ownership generation and verified package digest");
        chast::DisplayDriverEffectJournal mismatched;
        auto different_inventory = inventory;
        different_inventory.adapter_instances[1] = L"root\\usbmmidd\\unrelated";
        require(chast::prepare_display_driver_effect(mismatched, {DisplayDriverAction::Stop, different_inventory}, &error) &&
            chast::create_display_driver_store(chast::display_driver_pending_path(), mismatched, &error,
                nullptr, file.value, restored.operation_id) == INVALID_HANDLE_VALUE &&
            GetFileAttributesW(chast::display_driver_pending_path().c_str()) == INVALID_FILE_ATTRIBUTES,
            "a matching lifecycle capability cannot launch stop against a changed device baseline");
        require(chast::append_display_driver_lifecycle_store(file.value,
            DisplayDriverLifecyclePhase::StopConfirmed, stopped_inventory, &error),
            "post-stop frame retains the original restore baseline");
        if (scenario == "roundtrip") {
            CloseHandle(file.value); file.value = nullptr;
            file.value = chast::open_display_driver_lifecycle_store(path, restored.operation_id, &error);
            require(file.value != INVALID_HANDLE_VALUE && chast::load_display_driver_lifecycle_store(file.value, restored, &error) &&
                restored.phase == DisplayDriverLifecyclePhase::StopConfirmed && restored.restore_baseline.adapters == expected.adapters &&
                restored.restore_baseline.topology == expected.topology,
                "a new journal owner recovers the immutable pre-stop state");
            continue;
        }
        LARGE_INTEGER offset{}; offset.QuadPart = sizeof(chast::Frame);
        chast::Frame frame{}; DWORD bytes = 0;
        require(SetFilePointerEx(file.value, offset, nullptr, FILE_BEGIN) &&
            ReadFile(file.value, &frame, sizeof(frame), &bytes, nullptr) && bytes == sizeof(frame),
            "read second CDL3 frame for corruption injection");
        if (scenario == "desktop-immutable") {
            auto changed = uninstall_desktop_fixture(); changed.desktop.session_id = 3;
            std::vector<uint8_t> payload;
            require(chast::encode_display_uninstall_topology(changed, payload, &error), "encode a different login's valid desktop");
            std::copy(payload.begin(), payload.end(), frame.topology);
        } else frame.restore.runtime[0].status ^= DN_STARTED;
        if (scenario == "immutable" || scenario == "desktop-immutable") frame.checksum = chast::checksum(frame);
        require(SetFilePointerEx(file.value, offset, nullptr, FILE_BEGIN) &&
            WriteFile(file.value, &frame, sizeof(frame), &bytes, nullptr) && bytes == sizeof(frame) && FlushFileBuffers(file.value),
            "inject changed pre-stop runtime into the persisted second frame");
        require(!chast::load_display_driver_lifecycle_store(file.value, restored, &error) && !chast::display_driver_disk_idle(),
            "checksum corruption and valid-checksum baseline replacement both fail closed");
    }
    for (const std::string scenario : {"missing-adapter", "swapped-adapters", "wrong-package", "unowned", "unterminated-owner", "invalid-desktop"}) {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_lifecycle_pending_path();
        auto invalid = expected;
        if (scenario == "missing-adapter") invalid.adapters.pop_back();
        if (scenario == "swapped-adapters") std::swap(invalid.adapters[0], invalid.adapters[1]);
        if (scenario == "wrong-package") invalid.package_sha256 = std::string(64, 'c');
        if (scenario == "unowned") { auto external = ownership; external.owned = false; invalid.ownership_json = chast::virtual_display_install_json(external); }
        if (scenario == "unterminated-owner") invalid.ownership_json = std::string(8192, 'x');
        if (scenario == "invalid-desktop") invalid.topology[0] ^= 1;
        std::string error;
        require(chast::create_display_driver_lifecycle_store(path, chast::new_display_driver_lifecycle_id(&error),
                inventory, &error, &invalid) == INVALID_HANDLE_VALUE &&
            GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES && chast::display_driver_disk_idle(),
            "invalid restore evidence is rejected before publishing an uninstall intent");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_lifecycle_pending_path();
        Handle file;
        file.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create byte-format legacy CDL1 fixture");
        chast::FrameV1 legacy{};
        const auto id = chast::new_display_driver_lifecycle_id(nullptr);
        std::copy(id.begin(), id.end(), legacy.operation_id);
        legacy.sequence = 1;
        require(chast::pack_display_inventory(inventory, legacy.baseline) &&
            chast::pack_display_inventory(inventory, legacy.observed), "pack legacy baseline without restore metadata");
        legacy.checksum = chast::checksum(legacy);
        DWORD bytes = 0;
        require(WriteFile(file.value, &legacy, sizeof(legacy), &bytes, nullptr) && bytes == sizeof(legacy) && FlushFileBuffers(file.value),
            "persist the original CDL1 frame layout");
        std::string error;
        chast::DisplayDriverLifecycleState restored;
        require(chast::load_display_driver_lifecycle_store(file.value, restored, &error) && !restored.has_restore_baseline &&
            chast::append_display_driver_lifecycle_store(file.value, DisplayDriverLifecyclePhase::StopConfirmed, stopped_inventory, &error) &&
            chast::append_display_driver_lifecycle_store(file.value, DisplayDriverLifecyclePhase::RemoveIntent, stopped_inventory, &error) &&
            chast::append_display_driver_lifecycle_store(file.value, DisplayDriverLifecyclePhase::RemoveConfirmed,
                driver_probe(DisplayDriverAction::Remove, true), &error),
            "legacy CDL1 observes completion without inventing recovery metadata or mixing frame formats");
        LARGE_INTEGER size{};
        require(GetFileSizeEx(file.value, &size) && size.QuadPart == 4 * sizeof(legacy) &&
            chast::load_display_driver_lifecycle_store(file.value, restored, &error) && !restored.has_restore_baseline &&
            restored.phase == DisplayDriverLifecyclePhase::RemoveConfirmed &&
            chast::retire_display_driver_lifecycle_store(file.value, &error),
            "legacy append remains byte-compatible and can retire the completed uninstall");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_lifecycle_pending_path();
        std::string error;
        Handle file;
        file.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create byte-format CDL2 compatibility fixture");
        chast::FrameV2 legacy{};
        const auto id = chast::new_display_driver_lifecycle_id(nullptr);
        std::copy(id.begin(), id.end(), legacy.operation_id); legacy.sequence = 1;
        require(chast::pack_display_inventory(inventory, legacy.baseline) &&
            chast::pack_display_inventory(inventory, legacy.observed) && chast::pack_restore(inventory, expected, legacy.restore),
            "pack the original CDL2 runtime baseline without a desktop payload");
        legacy.checksum = chast::checksum(legacy);
        DWORD bytes = 0;
        require(WriteFile(file.value, &legacy, sizeof(legacy), &bytes, nullptr) && bytes == sizeof(legacy) && FlushFileBuffers(file.value),
            "persist exactly the previous CDL2 frame format");
        chast::DisplayDriverLifecycleState restored;
        require(chast::load_display_driver_lifecycle_store(file.value, restored, &error) && restored.has_restore_baseline &&
            restored.restore_baseline.topology.empty() && restored.restore_baseline.adapters == expected.adapters &&
            chast::append_display_driver_lifecycle_store(file.value, DisplayDriverLifecyclePhase::StopConfirmed, stopped_inventory, &error) &&
            chast::append_display_driver_lifecycle_store(file.value, DisplayDriverLifecyclePhase::RemoveIntent, stopped_inventory, &error) &&
            chast::append_display_driver_lifecycle_store(file.value, DisplayDriverLifecyclePhase::RemoveConfirmed,
                driver_probe(DisplayDriverAction::Remove, true), &error),
            "CDL2 remains readable and appendable without manufacturing an original desktop");
        LARGE_INTEGER size{};
        require(GetFileSizeEx(file.value, &size) && size.QuadPart == 4 * sizeof(legacy) &&
            chast::load_display_driver_lifecycle_store(file.value, restored, &error) && restored.restore_baseline.topology.empty() &&
            chast::retire_display_driver_lifecycle_store(file.value, &error),
            "CDL2 retains its byte size throughout completion and retirement");
    }
    chast::DisplayDriverLifecycleState state;
    state.operation_id = std::string(32, 'c'); state.phase = DisplayDriverLifecyclePhase::RemoveIntent;
    state.baseline = inventory; state.observed = stopped_inventory;
    state.has_restore_baseline = true; state.restore_baseline = expected;
    auto current_runtime = expected.adapters; current_runtime[0].status = 0;
    const auto assess = [&](const chast::DisplayDriverLifecycleState& s, bool pending,
                            const chast::VirtualDisplayProbe& observed,
                            const std::vector<chast::VirtualDisplayAdapterRuntime>& runtime,
                            const std::string& digest, const chast::VirtualDisplayInstallRecord& owner) {
        auto desktop = uninstall_desktop_fixture();
        if (observed.monitor_instances.empty()) desktop = select_uninstall_outputs(desktop, {0});
        std::vector<uint8_t> bytes;
        require(chast::encode_display_uninstall_topology(desktop, bytes, nullptr), "prepare current compensation desktop");
        return chast::assess_display_driver_compensation(s, pending, observed, runtime, digest, owner, bytes);
    };
    const auto ready = assess(state, false, stopped_inventory, current_runtime, ownership.package_sha256, ownership);
    require(ready.classification == Class::AdapterRestoreRequired &&
        ready.stopped_originally_running == std::vector<std::wstring>{inventory.adapter_instances[0]},
        "classification excludes the adapter that was already stopped before uninstall");
    require(assess(state, true, stopped_inventory, current_runtime, ownership.package_sha256, ownership).classification == Class::PendingCommand,
        "an unresolved command prevents considering any compensation");
    auto old = state; old.has_restore_baseline = false;
    require(assess(old, false, stopped_inventory, current_runtime, ownership.package_sha256, ownership).classification == Class::InsufficientBaseline,
        "legacy or missing evidence never becomes an executable restore guess");
    auto failed_owner = ownership; failed_owner.last_error = "remove failed";
    require(assess(state, false, stopped_inventory, current_runtime, ownership.package_sha256, failed_owner).classification == Class::AdapterRestoreRequired,
        "the expected post-failure diagnostic update does not change installation ownership");
    failed_owner.transaction_id = std::string(32, 'd');
    require(assess(state, false, stopped_inventory, current_runtime, ownership.package_sha256, failed_owner).classification == Class::IdentityConflict &&
        assess(state, false, stopped_inventory, current_runtime, std::string(64, 'd'), ownership).classification == Class::IdentityConflict,
        "changed installation generation or package digest blocks compensation");
    auto partial = stopped_inventory; partial.adapter_instances.pop_back();
    require(assess(state, false, partial, {}, ownership.package_sha256, ownership).classification == Class::PartialRemoval,
        "missing original adapters require exact repair instead of broad restart");
    auto foreign = stopped_inventory; foreign.adapter_instances[1] = L"root\\usbmmidd\\unrelated";
    require(assess(state, false, foreign, current_runtime, ownership.package_sha256, ownership).classification == Class::IdentityConflict,
        "an external adapter replacement cannot be attributed to this uninstall");
    require(assess(state, false, driver_probe(DisplayDriverAction::Remove, true), {}, ownership.package_sha256, ownership).classification == Class::DriverRemoved,
        "complete removal is distinguished from an adapter restart requirement");
    auto restarted = current_runtime; restarted[1].status = DN_STARTED;
    require(assess(state, false, stopped_inventory, restarted, ownership.package_sha256, ownership).classification == Class::IdentityConflict,
        "an externally started originally stopped adapter is not adopted by compensation");
    auto problem_runtime = current_runtime;
    problem_runtime[0].status = DN_HAS_PROBLEM; problem_runtime[0].problem = 22;
    auto incomplete_runtime = current_runtime; incomplete_runtime.pop_back();
    require(assess(state, false, stopped_inventory, problem_runtime, ownership.package_sha256, ownership).classification == Class::InsufficientBaseline &&
        assess(state, false, stopped_inventory, incomplete_runtime, ownership.package_sha256, ownership).classification == Class::InsufficientBaseline,
        "problem states and incomplete current runtime do not authorize an adapter restore");
    require(assess(state, false, stopped_inventory, expected.adapters, ownership.package_sha256, ownership).classification == Class::OutputRestoreRequired &&
        assess(state, false, inventory, expected.adapters, ownership.package_sha256, ownership).classification == Class::LayoutVerificationRequired,
        "adapter and output observations never claim complete layout rollback");
    unsigned diagnostics = 0;
    for (const std::string scenario : {"adapter", "output", "layout", "partial", "removed", "legacy",
             "pending", "live-owner", "missing-gate", "corrupt", "untrusted", "scan-failure",
             "scan-change", "runtime-failure", "runtime-incomplete", "runtime-change", "owner-failure",
             "owner-change", "package-failure", "package-change", "external", "originally-stopped",
             "desktop-read-failure", "desktop-recheck-failure", "desktop-change", "different-user", "different-session",
             "different-login", "physical-moved", "physical-missing", "active-without-pnp", "inactive-with-pnp", "no-original-desktop",
             "desktop-recovery-pending", "desktop-recovery-unreadable", "desktop-recovery-late",
             "no-original-boot", "different-boot", "current-boot-missing", "current-boot-change"}) {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_lifecycle_pending_path();
        std::string error;
        Handle file;
        auto restore = expected;
        if (scenario == "no-original-desktop") restore.topology.clear();
        if (scenario == "no-original-boot") {
            auto old_desktop = uninstall_desktop_fixture();
            old_desktop.desktop.boot_id = 0; old_desktop.desktop.has_boot_id = false;
            require(chast::encode_display_uninstall_topology(old_desktop, restore.topology, &error), "prepare an original CUT1 without boot evidence");
        }
        file.value = chast::create_display_driver_lifecycle_store(path,
            chast::new_display_driver_lifecycle_id(&error), inventory, &error, &restore);
        require(file.value != INVALID_HANDLE_VALUE, "prepare a durable uninstall diagnosis fixture");
        require(chast::append_display_driver_lifecycle_store(file.value, DisplayDriverLifecyclePhase::StopConfirmed,
                stopped_inventory, &error) && chast::append_display_driver_lifecycle_store(file.value,
                DisplayDriverLifecyclePhase::RemoveIntent, stopped_inventory, &error),
            "prepare the partial uninstall phase without executing a driver command");
        if (scenario == "legacy") {
            chast::FrameV1 legacy{};
            const auto id = chast::new_display_driver_lifecycle_id(nullptr);
            std::copy(id.begin(), id.end(), legacy.operation_id); legacy.sequence = 1;
            require(chast::pack_display_inventory(inventory, legacy.baseline) &&
                chast::pack_display_inventory(inventory, legacy.observed), "prepare diagnostic CDL1 evidence");
            legacy.checksum = chast::checksum(legacy);
            LARGE_INTEGER begin{}; DWORD written = 0;
            require(SetFilePointerEx(file.value, begin, nullptr, FILE_BEGIN) &&
                WriteFile(file.value, &legacy, sizeof(legacy), &written, nullptr) && written == sizeof(legacy) &&
                SetEndOfFile(file.value) && FlushFileBuffers(file.value), "save original CDL1 format for diagnosis");
        }
        if (scenario == "corrupt") {
            LARGE_INTEGER begin{}; DWORD written = 0; const char invalid = 0;
            require(SetFilePointerEx(file.value, begin, nullptr, FILE_BEGIN) &&
                WriteFile(file.value, &invalid, 1, &written, nullptr) && written == 1 && FlushFileBuffers(file.value),
                "inject unreadable lifecycle evidence");
        }
        const auto bytes_of = [](HANDLE handle) {
            LARGE_INTEGER size{}, begin{}; DWORD read_bytes = 0;
            require(GetFileSizeEx(handle, &size) && size.QuadPart > 0 && size.QuadPart < 1024 * 1024,
                "snapshot bounded journal bytes before diagnosis");
            std::vector<char> bytes(static_cast<size_t>(size.QuadPart));
            require(SetFilePointerEx(handle, begin, nullptr, FILE_BEGIN) &&
                ReadFile(handle, bytes.data(), static_cast<DWORD>(bytes.size()), &read_bytes, nullptr) &&
                read_bytes == bytes.size(), "read exact journal bytes for non-mutation comparison");
            return bytes;
        };
        const auto before = bytes_of(file.value);
        if (scenario != "live-owner") { CloseHandle(file.value); file.value = nullptr; }
        if (scenario == "missing-gate")
            require(DeleteFileW((dir.root + L"\\chast\\display-driver.transaction-gate").c_str()),
                "remove only the fixture gate to check diagnostics never recreate it");
        Handle pending;
        if (scenario == "pending") {
            pending.value = CreateFileW(chast::display_driver_pending_path().c_str(), GENERIC_WRITE,
                FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            require(pending.value != INVALID_HANDLE_VALUE, "hold a fixture-only unknown command pending");
        }
        unsigned scans = 0, runtimes = 0, owners = 0, packages = 0, desktops = 0, recovery_reads = 0;
        auto observed = stopped_inventory;
        auto states = current_runtime;
        if (scenario == "output" || scenario == "layout") states = expected.adapters;
        if (scenario == "layout") observed = inventory;
        if (scenario == "inactive-with-pnp") { observed = inventory; states = expected.adapters; }
        if (scenario == "partial") observed.adapter_instances.pop_back();
        if (scenario == "removed") observed = driver_probe(DisplayDriverAction::Remove, true);
        if (scenario == "external") observed.adapter_instances[1] = L"root\\usbmmidd\\unrelated";
        if (scenario == "originally-stopped") states[1].status = DN_STARTED;
        chast::DisplayDriverCompensationAssessment diagnostic;
        // A failure must clear a previously populated candidate list.
        diagnostic = ready;
        deny_store_directory = scenario == "untrusted";
        const bool diagnosed = chast::diagnose_display_driver_lifecycle_store(path, diagnostic, &error,
            [&] {
                ++scans; auto value = observed;
                if (scenario == "scan-failure" || (scenario == "scan-change" && scans == 2))
                    value.scan_error = "injected unstable observation";
                return value;
            },
            [&](const auto& ids, auto& value, std::string*) {
                ++runtimes;
                require(ids == inventory.adapter_instances, "diagnosis queries only intact original adapter identities");
                if (scenario == "adapter" && runtimes == 1) {
                    for (const auto& locked_path : {path, dir.root + L"\\chast\\display-driver.transaction-gate"}) {
                        Handle competing;
                        competing.value = CreateFileW(locked_path.c_str(), GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                        const DWORD denied = GetLastError();
                        require(competing.value == INVALID_HANDLE_VALUE && denied == ERROR_SHARING_VIOLATION,
                            "diagnosis excludes competing lifecycle writers and command owners while observing runtime");
                    }
                }
                value = states;
                if (scenario == "runtime-incomplete") value.pop_back();
                if (scenario == "runtime-change" && runtimes == 2) value[0].status = DN_STARTED;
                return scenario != "runtime-failure";
            },
            [&](chast::VirtualDisplayInstallRecord* value) {
                ++owners; *value = ownership;
                value->last_error = "remove failed";
                if (scenario == "owner-change" && owners == 2) value->transaction_id = std::string(32, 'e');
                return scenario != "owner-failure";
            },
            [&](std::string* digest, std::string*) {
                ++packages;
                *digest = scenario == "package-change" ? std::string(64, 'e') : ownership.package_sha256;
                return scenario != "package-failure";
            },
            [&](auto& bytes, std::string* detail) {
                ++desktops;
                auto current_desktop = uninstall_desktop_fixture();
                if (scenario != "layout" && scenario != "active-without-pnp")
                    current_desktop = select_uninstall_outputs(current_desktop, {0});
                if (scenario == "physical-missing") current_desktop = select_uninstall_outputs(current_desktop, {});
                if (scenario == "different-user") current_desktop.desktop.owner_sid = "S-1-5-21-1-2-3-1002";
                if (scenario == "different-session") ++current_desktop.desktop.session_id;
                if (scenario == "different-login") ++current_desktop.desktop.authentication_id;
                if (scenario == "different-boot" || (scenario == "current-boot-change" && desktops == 2)) ++current_desktop.desktop.boot_id;
                if (scenario == "current-boot-missing") { current_desktop.desktop.boot_id = 0; current_desktop.desktop.has_boot_id = false; }
                if (scenario == "physical-moved" || (scenario == "desktop-change" && desktops == 2))
                    ++current_desktop.layout.modes[0].sourceMode.position.x;
                if (scenario == "desktop-read-failure" || (scenario == "desktop-recheck-failure" && desktops == 2)) return false;
                return chast::encode_display_uninstall_topology(current_desktop, bytes, detail);
            },
            [&](std::string* detail) {
                ++recovery_reads;
                if (scenario == "desktop-recovery-pending") { *detail = "isolated topology transaction is pending"; return false; }
                if (scenario == "desktop-recovery-unreadable") { *detail = "isolated persistent-mode state cannot be read"; return false; }
                if (scenario == "desktop-recovery-late" && recovery_reads == 2) { *detail = "late isolated recovery intent"; return false; }
                return true;
            });
        deny_store_directory = false;
        const bool unavailable = scenario == "live-owner" || scenario == "missing-gate" ||
            scenario == "corrupt" || scenario == "untrusted";
        require(diagnosed == !unavailable, "diagnosis rejects inaccessible, active or invalid lifecycle evidence");
        Class wanted = Class::InsufficientBaseline;
        if (scenario == "adapter") wanted = Class::AdapterRestoreRequired;
        if (scenario == "output" || scenario == "inactive-with-pnp") wanted = Class::OutputRestoreRequired;
        if (scenario == "layout") wanted = Class::LayoutVerificationRequired;
        if (scenario == "partial") wanted = Class::PartialRemoval;
        if (scenario == "removed") wanted = Class::DriverRemoved;
        if (scenario == "pending") wanted = Class::PendingCommand;
        if (scenario == "desktop-recovery-pending" || scenario == "desktop-recovery-unreadable" ||
            scenario == "desktop-recovery-late") wanted = Class::PendingDesktopRecovery;
        if (scenario == "scan-failure" || scenario == "scan-change" || scenario == "runtime-change" ||
            scenario == "owner-change" || scenario == "package-change" || scenario == "external" ||
            scenario == "originally-stopped" || scenario == "desktop-change" || scenario == "different-user" ||
            scenario == "different-session" || scenario == "different-login" || scenario == "physical-moved" ||
            scenario == "physical-missing" || scenario == "active-without-pnp" || scenario == "different-boot" ||
            scenario == "current-boot-change") wanted = Class::IdentityConflict;
        require(diagnostic.classification == wanted &&
            diagnostic.stopped_originally_running == (scenario == "adapter"
                ? std::vector<std::wstring>{inventory.adapter_instances[0]} : std::vector<std::wstring>{}),
            "diagnosis publishes only proved categories and excludes originally stopped adapters");
        if (unavailable || scenario == "pending")
            require(scans == 0 && runtimes == 0 && owners == 0 && packages == 0 && desktops == 0,
                "active, pending or invalid evidence stops all device and package observations");
        if (scenario == "removed" || scenario == "legacy")
            require(scans == 2 && runtimes == 0 && owners == 0 && packages == 0 && desktops == 0,
                "removed and legacy records use stable inventory without inventing package or runtime evidence");
        if (scenario == "partial" || scenario == "external")
            require(runtimes == 0, "partial and replaced devices are never queried as intact original adapters");
        if (scenario == "no-original-desktop" || scenario == "no-original-boot")
            require(scans == 2 && desktops == 0 && packages == 0 && owners == 0 && runtimes == 0 && recovery_reads == 0,
                "missing original desktop or boot evidence never adopts current data or consults unrelated recovery state");
        if (wanted == Class::PendingDesktopRecovery && scenario != "desktop-recovery-late")
            require(recovery_reads == 1 && desktops == 0 && packages == 0 && runtimes == 0,
            "another pending or inaccessible desktop journal blocks compensation evidence collection");
        if (scenario == "desktop-recovery-late") require(recovery_reads == 2 && desktops == 2,
            "a second recovery ownership check rejects a journal appearing during preflight");
        if (scenario == "different-user" || scenario == "different-session" || scenario == "different-login" || scenario == "different-boot")
            require(diagnostic.desktop.classification == chast::DisplayUninstallDesktopCheck::ContextChanged,
                "production diagnostic reports the login mismatch separately from runtime recovery");
        if (scenario == "physical-moved" || scenario == "physical-missing")
            require(diagnostic.desktop.classification == chast::DisplayUninstallDesktopCheck::LayoutChanged,
                "production diagnostic preserves a changed or missing physical output");
        if (!file.value) file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(file.value != INVALID_HANDLE_VALUE && bytes_of(file.value) == before &&
            GetFileAttributesW((path + L".last").c_str()) == INVALID_FILE_ATTRIBUTES,
            "diagnosis preserves every lifecycle byte and never retires the pending journal");
        if (scenario == "missing-gate")
            require(GetFileAttributesW((dir.root + L"\\chast\\display-driver.transaction-gate").c_str()) == INVALID_FILE_ATTRIBUTES,
                "read-only diagnosis leaves an absent transaction gate absent");
        require(std::string(chast::display_driver_compensation_class_name(wanted)) != "unknown",
            "diagnostic classes have stable names for recovery CLI output");
        ++diagnostics;
    }
    std::printf("uninstall read-only diagnostic scenarios: %u/%u PASS\n", diagnostics, diagnostics);
    std::printf("uninstall restore-baseline capture, persistence, compatibility and classification PASS\n");
}
int owner(const std::wstring& requested) {
    const bool growth = requested.starts_with(L"growth-");
    const bool installing = requested.starts_with(L"install-");
    const bool lifecycle = installing || requested.starts_with(L"uninstall-");
    const auto scenario = growth ? requested.substr(7) : lifecycle ? requested.substr(installing ? 8 : 10) : requested;
    const bool durable_remove_timeout = lifecycle && !installing && scenario == L"durable-remove-timeout";
    Mapping map(map_name(), false); owner_process = true;
    auto lease = scenario == L"wrong-capability" ? chast::DisplayChangeLease::mode(L"memory-installer", nullptr)
                                                 : chast::DisplayChangeLease::topology(nullptr);
    require(lease != nullptr, "owner acquires its explicit display capability");
    chast::VirtualDisplayProbe baseline;
    if (growth) {
        require(lease->retain_growth_journal(map.handle.value, nullptr), "retain isolated growth section before launching helper");
        const auto path = topology_store_path();
        Handle topology_store;
        std::string store_error;
        topology_store.value = chast::open_display_topology_store(path, &store_error);
        require(topology_store.value != INVALID_HANDLE_VALUE && topology_store.value != nullptr,
            "open the isolated durable topology journal for growth");
        require(lease->retain_topology_store(topology_store.value, nullptr),
            "retain the durable topology journal capability before launching helper");
        baseline.platform_supported = baseline.adapter_present = baseline.service_registered = true;
        baseline.adapter_instances = {L"root\\usbmmidd\\test"};
    }
    Handle package;
    DWORD code = 99; std::string error;
    Handle uninstall_lifecycle;
    std::string uninstall_operation_id;
    if (durable_remove_timeout) {
        const auto lifecycle_baseline = driver_probe(chast::DisplayDriverAction::Stop, false);
        uninstall_operation_id = chast::new_display_driver_lifecycle_id(&error);
        uninstall_lifecycle.value = chast::create_display_driver_lifecycle_store(
            chast::display_driver_lifecycle_pending_path(), uninstall_operation_id, lifecycle_baseline, &error);
        require(uninstall_lifecycle.value != INVALID_HANDLE_VALUE,
            "persist the whole uninstall lifecycle before submitting its first command");
    }
    package.value = CreateFileW(package_name().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(package.value != INVALID_HANDLE_VALUE, "retain only the temporary test package file");
    const auto exe = executable();
    chast::DisplayDriverEffectRequest lifecycle_effect{};
    const chast::DisplayDriverEffectRequest* active_effect = nullptr;
    std::vector<uintptr_t> packages = {reinterpret_cast<uintptr_t>(package.value)};
    if (scenario == L"no-package") packages.clear();
    const auto launch = [&](const std::wstring& step, DWORD* result, std::string* detail) {
        return chast::run_display_installer(scenario == L"missing-installer" ? exe + L".missing" : exe,
            {L"--fake", step, L"spaced argument", L"quoted \"argument\"", L"C:\\trailing path\\"}, L"",
            scenario == L"timeout" ? 100 : 7000, result, detail, *lease, packages,
            scenario == L"missing-helper" ? exe + L".missing" : exe, growth ? &baseline : nullptr,
            active_effect);
    };
    const bool ok = lifecycle ? chast::run_usbmmidd_driver_lifecycle(installing,
        [&](const auto& args, uint32_t, uint32_t* result, std::string* detail) {
            const LONG count = InterlockedIncrement(&state->commands);
            require(args[0] == (installing ? L"install" : count == 1 ? L"stop" : L"remove"),
                    "production lifecycle orders supervised commands");
            require(file_locked() && !chast::DisplayChangeLease::topology(nullptr),
                    "caller retains package and topology ownership between commands");
            if (durable_remove_timeout) {
                const auto action = args[0] == L"stop" ? chast::DisplayDriverAction::Stop : chast::DisplayDriverAction::Remove;
                if (action == chast::DisplayDriverAction::Remove) {
                    const auto stopped = driver_probe(chast::DisplayDriverAction::Stop, true);
                    require(chast::append_display_driver_lifecycle_store(uninstall_lifecycle.value,
                        chast::DisplayDriverLifecyclePhase::StopConfirmed, stopped, &error) &&
                        chast::append_display_driver_lifecycle_store(uninstall_lifecycle.value,
                            chast::DisplayDriverLifecyclePhase::RemoveIntent, stopped, &error),
                        "persist confirmed stop and remove intent under the same lifecycle identity");
                }
                InterlockedExchange(&state->effect_stage, count == 1 ? 1 : 0);
                lifecycle_effect = {action, driver_probe(action, false), count == 2 ? 100u : 7000u};
                lifecycle_effect.durable_path = chast::display_driver_pending_path();
                lifecycle_effect.lifecycle_store = uninstall_lifecycle.value;
                lifecycle_effect.lifecycle_operation_id = uninstall_operation_id;
                active_effect = &lifecycle_effect;
            }
            const bool complete = launch(count == 1 ? scenario : L"success", &code, detail);
            if (durable_remove_timeout) active_effect = nullptr;
            *result = code; return complete;
        }, [&](std::string*) { InterlockedExchange(&state->confirmed, 1); return true; }, &error)
        : launch(scenario, &code, &error);
    const bool expected = scenario == L"success" || (!lifecycle && scenario == L"nonzero") || scenario == L"descendant";
    if (ok != expected) std::printf("detail: %s\n", error.c_str());
    require(ok == expected, "launcher returns only a confirmed complete process tree");
    if (ok) require(code == (scenario == L"nonzero" ? 17u : 0u), "installer exit status is preserved separately from launch success");
    else require(!error.empty(), "failed launch or pending drain reports a reason");
    if (lifecycle) require(state->commands == (ok && !installing ? 2 : durable_remove_timeout ? 2 : 1) &&
        state->confirmed == (ok ? 1 : 0),
        "failed stop never advances to remove or completion, including a supervised timeout");
    state->code = code; InterlockedExchange(&state->result, ok ? 1 : 0);
    return 0;
}
int fake(int argc, wchar_t** argv) {
    Mapping map(map_name(), false);
    require(argc == 6 && std::wstring(argv[3]) == L"spaced argument" && std::wstring(argv[4]) == L"quoted \"argument\"" &&
            std::wstring(argv[5]) == L"C:\\trailing path\\", "installer arguments preserve spaces, quotes and trailing slashes");
    InterlockedExchange(&state->installer, GetCurrentProcessId());
    require(!chast::display_installer_idle() && !chast::DisplayChangeLease::topology(nullptr) &&
            !chast::DisplayChangeLease::mode(L"other-output", nullptr), "installer is assigned to the job before user code runs");
    const std::wstring scenario = argv[2];
    if (scenario == L"descendant" || scenario == L"descendant-orphan") {
        std::wstring command = L"\"" + executable() + L"\" --descendant";
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
        require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, nullptr, &startup, &child) != FALSE, "fake installer creates an inheriting descendant");
        CloseHandle(child.hThread); CloseHandle(child.hProcess);
        require(until([] { return state->descendant != 0; }), "descendant is running before installer exits");
        return 0;
    }
    InterlockedExchange(&state->ready, 1);
    if (scenario == L"orphan" || scenario == L"timeout" || scenario == L"guardian-crash" ||
        scenario == L"guardian-only" || scenario == L"container-orphan")
        require(until([] { return state->release != 0; }), "supervisor releases the isolated delayed installer");
    InterlockedIncrement(&state->writes);
    return scenario == L"nonzero" ? 17 : 0;
}
void scenario(const std::wstring& requested, unsigned index) {
    const bool growth = requested.starts_with(L"growth-");
    const bool installing = requested.starts_with(L"install-");
    const bool lifecycle = installing || requested.starts_with(L"uninstall-");
    const auto name = growth ? requested.substr(7) : lifecycle ? requested.substr(installing ? 8 : 10) : requested;
    const bool durable_remove_timeout = lifecycle && !installing && name == L"durable-remove-timeout";
    std::unique_ptr<StoreDirectory> driver_store;
    if (durable_remove_timeout) driver_store = std::make_unique<StoreDirectory>(index + 200);
    const auto map = L"chast-installer-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(index);
    Mapping mapping(map, true);
    wchar_t temp[MAX_PATH]{}; GetTempPathW(MAX_PATH, temp);
    const auto package = (std::filesystem::path(temp) / (map + L".package")).wstring();
    std::wstring topology_root, topology_path;
    if (growth) {
        topology_root = (std::filesystem::path(temp) / (map + L".topology")).wstring();
        require(CreateDirectoryW(topology_root.c_str(), nullptr) != FALSE,
            "create an isolated topology journal directory for growth");
        topology_path = (std::filesystem::path(topology_root) / L"DisplayRecovery" /
                         L"display-topology.pending").wstring();
        std::string store_error;
        Handle topology_store;
        topology_store.value = chast::create_display_topology_store(topology_path, &store_error);
        require(topology_store.value != INVALID_HANDLE_VALUE,
            "create a protected isolated topology journal for growth");
        const uint32_t recovery_marker = 0x43564435;
        require(chast::append_display_topology_record(topology_store.value,
                    chast::DisplayTopologyRecordKind::Recovery, &recovery_marker,
                    sizeof(recovery_marker), &store_error),
            "persist the isolated topology recovery intent before growth");
        CloseHandle(topology_store.value);
        topology_store.value = nullptr;
    }
    {
        Handle file; file.value = CreateFileW(package.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create a unique disposable test package file");
    }
    SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", map.c_str());
    SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_FILE", package.c_str());
    if (growth) SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_TOPOLOGY_STORE", topology_path.c_str());
    if (name == L"before-launch") state->checkpoint = 1;
    Handle parent, guardian, container;
    struct Cleanup {
        Handle& parent; std::wstring file, topology_root, topology_path;
        ~Cleanup() {
            InterlockedExchange(&state->release, 1);
            if (parent.value) { DWORD pid = GetProcessId(parent.value); stop(pid); }
            stop(state->installer); stop(state->descendant);
            if (state->guardian) {
                Handle guard; guard.value = OpenProcess(SYNCHRONIZE, FALSE, state->guardian);
                if (guard.value && WaitForSingleObject(guard.value, 3000) == WAIT_TIMEOUT) stop(state->guardian);
            }
            DeleteFileW(file.c_str());
            if (!topology_path.empty()) {
                DeleteFileW(topology_path.c_str());
                DeleteFileW((topology_path + L".last").c_str());
                RemoveDirectoryW((std::filesystem::path(topology_root) / L"DisplayRecovery").c_str());
                RemoveDirectoryW(topology_root.c_str());
            }
            SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", nullptr);
            SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_FILE", nullptr);
            SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_TOPOLOGY_STORE", nullptr);
        }
    } cleanup{parent, package, topology_root, topology_path};
    std::wstring command = L"\"" + executable() + L"\" --owner " + requested;
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    const bool in_container = name == L"container-orphan";
    require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | (in_container ? CREATE_SUSPENDED : 0),
        nullptr, nullptr, &startup, &child) != FALSE, "launch isolated installer owner");
    parent.value = child.hProcess;
    if (in_container) {
        container.value = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
        const bool assigned = container.value && SetInformationJobObject(container.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) &&
            AssignProcessToJobObject(container.value, child.hProcess) && ResumeThread(child.hThread) != DWORD(-1);
        CloseHandle(child.hThread);
        require(assigned, "launch owner inside a disposable kill-on-close container");
    } else CloseHandle(child.hThread);
    if (durable_remove_timeout) {
        require(WaitForSingleObject(parent.value, 10000) == WAIT_OBJECT_0 && state->result == 0 &&
            state->commands == 2 && state->confirmed == 0 && state->writes == 2,
            "stop is confirmed before remove times out, with no false lifecycle completion");
        const auto pending_path = chast::display_driver_pending_path();
        Handle stop_record, remove_record;
        stop_record.value = CreateFileW((pending_path + L".last").c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        remove_record.value = CreateFileW(pending_path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        chast::DisplayDriverEffectJournal saved_stop, pending_remove;
        require(stop_record.value != INVALID_HANDLE_VALUE && remove_record.value != INVALID_HANDLE_VALUE &&
            chast::load_display_driver_store(stop_record.value, saved_stop, nullptr) &&
            chast::load_display_driver_store(remove_record.value, pending_remove, nullptr) &&
            saved_stop.action == chast::DisplayDriverAction::Stop && saved_stop.outcome == 2 &&
            pending_remove.action == chast::DisplayDriverAction::Remove && pending_remove.execution == 3 &&
            pending_remove.outcome == 0 && !chast::display_driver_disk_idle(),
            "durable stop evidence remains alongside the pending remove phase");
        const auto lifecycle_path = chast::display_driver_lifecycle_pending_path();
        std::string recovery_error;
        Handle lifecycle_record;
        lifecycle_record.value = CreateFileW(lifecycle_path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        chast::DisplayDriverLifecycleState lifecycle_state;
        require(lifecycle_record.value != INVALID_HANDLE_VALUE &&
            chast::load_display_driver_lifecycle_store(lifecycle_record.value, lifecycle_state, &recovery_error) &&
            lifecycle_state.phase == chast::DisplayDriverLifecyclePhase::RemoveIntent,
            "the shared uninstall lifecycle retains its confirmed stop and pending remove phase");
        CloseHandle(lifecycle_record.value); lifecycle_record.value = nullptr;
        Handle lifecycle_write_probe;
        lifecycle_write_probe.value = CreateFileW(lifecycle_path.c_str(), GENERIC_WRITE | DELETE,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        require(lifecycle_write_probe.value == INVALID_HANDLE_VALUE &&
            GetLastError() == ERROR_SHARING_VIOLATION,
            "the orphaned command guardian inherits the exclusive lifecycle capability until it exits");
        CloseHandle(stop_record.value); stop_record.value = nullptr;
        CloseHandle(remove_record.value); remove_record.value = nullptr;
        require(!chast::recover_display_driver_store(pending_path, &recovery_error),
            "live remove guardian keeps the durable lifecycle record exclusively owned");
        require(!chast::recover_display_driver_lifecycle_store(lifecycle_path, &recovery_error),
            "lifecycle recovery waits until the per-command guardian has relinquished its journal");
        guardian.value = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, state->guardian);
        require(guardian.value != nullptr, "retain remove helper before simulating complete supervisor loss");
        stop(state->guardian);
        require(WaitForSingleObject(guardian.value, 3000) == WAIT_OBJECT_0,
            "remove helper exits before a fresh process takes over its journal");
        const auto recover_in_new_process = [&](bool expected) {
            std::wstring recovery = L"\"" + executable() + L"\" --effect-recover " + (expected ? L"yes" : L"no");
            PROCESS_INFORMATION worker{};
            require(CreateProcessW(executable().c_str(), recovery.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                nullptr, nullptr, &startup, &worker), "start a fresh process to recover the multi-step uninstall");
            Handle process; process.value = worker.hProcess; CloseHandle(worker.hThread);
            DWORD code = 99;
            require(WaitForSingleObject(process.value, 7000) == WAIT_OBJECT_0 &&
                GetExitCodeProcess(process.value, &code) && code == 0,
                "fresh process applies only the expected durable remove decision");
        };
        recover_in_new_process(false);
        require(!chast::display_driver_disk_idle(),
            "fresh recovery leaves the transaction pending while the stopped driver remains installed");
        InterlockedExchange(&state->effect_stage, 1);
        recover_in_new_process(true);
        require(!chast::display_driver_disk_idle(),
            "per-command completion does not retire the still-active uninstall lifecycle");
        require(chast::recover_display_driver_lifecycle_store(lifecycle_path, &recovery_error, false,
            [&] { return driver_probe(chast::DisplayDriverAction::Remove, true); }) &&
            chast::display_driver_disk_idle() &&
            GetFileAttributesW((lifecycle_path + L".last").c_str()) != INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW((pending_path + L".last").c_str()) != INVALID_FILE_ATTRIBUTES,
            "fresh lifecycle recovery retires only after complete removal is independently observed");
        Handle final_record;
        final_record.value = CreateFileW((pending_path + L".last").c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        chast::DisplayDriverEffectJournal saved_remove;
        require(final_record.value != INVALID_HANDLE_VALUE &&
            chast::load_display_driver_store(final_record.value, saved_remove, nullptr) &&
            saved_remove.action == chast::DisplayDriverAction::Remove && saved_remove.outcome == 2,
            "the terminal durable record identifies the confirmed remove phase, not the earlier stop");
        require(state->writes == 2 && !file_locked(),
            "recovery observes the late effect without replaying stop or remove commands");
        return;
    }
    const bool delayed = name == L"before-launch" || name == L"orphan" || name == L"timeout" ||
        name == L"descendant" || name == L"descendant-orphan" || name == L"guardian-crash" ||
        name == L"guardian-only" || in_container;
    if (delayed) {
        require(until([&] { return state->ready || WaitForSingleObject(parent.value, 0) == WAIT_OBJECT_0; }) && state->ready,
                "owner reaches the controlled installer boundary");
        guardian.value = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, state->guardian);
        require(guardian.value != nullptr, "independent guardian is retained");
        if (name == L"guardian-crash" || name == L"guardian-only") {
            Handle installer; installer.value = OpenProcess(SYNCHRONIZE, FALSE, state->installer);
            require(installer.value != nullptr, "retain the fake installer handle before losing both supervisors");
            stop(state->guardian);
            if (name == L"guardian-crash") stop(child.dwProcessId);
            require(WaitForSingleObject(installer.value, 7000) == WAIT_OBJECT_0 && state->writes == 0,
                    "guardian loss cannot leave further installer work running unsupervised");
        } else if (name == L"timeout") {
            require(WaitForSingleObject(parent.value, 3000) == WAIT_OBJECT_0 && state->result == 0,
                    "timeout returns failure while the installer remains supervised");
        } else if (in_container) { CloseHandle(container.value); container.value = nullptr; }
        else if (name != L"descendant") stop(child.dwProcessId);
        if (name != L"before-launch" && name != L"guardian-crash" && name != L"guardian-only") {
            require(!chast::display_installer_idle() && !chast::DisplayChangeLease::topology(nullptr) && file_locked(),
                    "running installers retain both package protection and topology exclusion");
            require(state->writes == 0, "no simulated driver completion before the chosen boundary");
        }
        InterlockedExchange(&state->release, 1);
        require(until([] { return chast::display_installer_idle(); }), "installer and all descendants drain before recovery can proceed");
        require(WaitForSingleObject(guardian.value, 7000) == WAIT_OBJECT_0, "guardian releases after the complete process tree");
    }
    require(WaitForSingleObject(parent.value, 10000) == WAIT_OBJECT_0, "owner call terminates");
    const bool killed = name == L"orphan" || name == L"before-launch" || name == L"descendant-orphan" || name == L"guardian-crash" || in_container;
    if (!killed) {
        DWORD code = 99;
        require(GetExitCodeProcess(parent.value, &code) && code == 0, "owner validates launcher outcome");
    }
    require(until([] { return chast::DisplayChangeLease::topology(nullptr) != nullptr; }), "drained installer releases topology exclusion");
    require(!file_locked(), "verified package protection releases after the installer is done");
    const bool writes = name == L"success" || name == L"nonzero" || name == L"orphan" || name == L"timeout" ||
        name == L"descendant" || name == L"descendant-orphan" || in_container;
    const bool removed = lifecycle && !installing && (name == L"success" || name == L"descendant");
    require(state->writes == (removed ? 2 : writes ? 1 : 0), "only launched fake installer work changes the shared test state");
    if (lifecycle && !removed && !(installing && name == L"success")) require(state->commands == 1 && state->confirmed == 0,
        "no remove or completion after stop failure, caller exit or pending drain");
    if (growth) require(state->growth.count == 1 && state->growth.steps[0].execution == (name == L"before-launch" ? 1 : 2) &&
        state->growth.steps[0].observed == 0 && state->growth.settled == 0,
        "job evidence distinguishes no launch from drained execution without claiming driver effect completion");
    if (growth && name == L"success") {
        Handle topology_store;
        topology_store.value = chast::open_display_topology_store(topology_path, nullptr);
        std::vector<chast::DisplayTopologyRecord> records;
        bool partial = false;
        require(topology_store.value != INVALID_HANDLE_VALUE &&
                    chast::load_display_topology_records(topology_store.value, records, &partial, nullptr) &&
                    !partial && records.size() >= 3 &&
                    records.back().kind == chast::DisplayTopologyRecordKind::Growth &&
                    records.back().payload.size() == sizeof(chast::DisplayGrowthJournal),
                "installer guardian durably appends its final CDG1 growth evidence");
        if (!records.empty() && records.back().payload.size() == sizeof(chast::DisplayGrowthJournal)) {
            chast::DisplayGrowthJournal saved{};
            std::memcpy(&saved, records.back().payload.data(), sizeof(saved));
            require(chast::valid_display_growth_journal(saved) && saved.count == 1 &&
                        saved.steps[0].execution == 2 && saved.steps[0].observed == 0 &&
                        saved.settled == 0,
                    "durable CDG1 evidence retains drained execution without inventing device confirmation");
        }
    }
}
int effect_owner(const std::wstring& requested) {
    const bool durable = requested.starts_with(L"durable-");
    const auto scenario = durable ? requested.substr(8) : requested;
    Mapping map(map_name(), false); owner_process = true;
    auto lease = chast::DisplayChangeLease::topology(nullptr);
    require(lease != nullptr, "effect owner reserves topology before observing the driver");
    Handle package;
    package.value = CreateFileW(package_name().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(package.value != INVALID_HANDLE_VALUE, "effect owner retains its disposable package file");
    const auto action = scenario.starts_with(L"stop") ? chast::DisplayDriverAction::Stop :
        scenario.starts_with(L"remove") ? chast::DisplayDriverAction::Remove : chast::DisplayDriverAction::Install;
    const bool timeout = scenario.ends_with(L"timeout");
    const bool process_timeout = scenario == L"process-timeout";
    DWORD code = 99; std::string error;
    chast::DisplayDriverEffectRequest effect{action, driver_probe(action, false), timeout && !process_timeout ? 100u : 7000u};
    Handle lifecycle;
    if (durable) {
        effect.durable_path = chast::display_driver_pending_path();
        if (action == chast::DisplayDriverAction::Stop || action == chast::DisplayDriverAction::Remove) {
            const auto lifecycle_baseline = driver_probe(chast::DisplayDriverAction::Stop, false);
            effect.lifecycle_operation_id = chast::new_display_driver_lifecycle_id(&error);
            lifecycle.value = chast::create_display_driver_lifecycle_store(
                chast::display_driver_lifecycle_pending_path(), effect.lifecycle_operation_id,
                lifecycle_baseline, &error);
            require(lifecycle.value != INVALID_HANDLE_VALUE,
                "durable stop/remove effect fixture creates its shared lifecycle first");
            if (action == chast::DisplayDriverAction::Remove) {
                const auto stopped = driver_probe(chast::DisplayDriverAction::Stop, true);
                require(chast::append_display_driver_lifecycle_store(lifecycle.value,
                            chast::DisplayDriverLifecyclePhase::StopConfirmed, stopped, &error) &&
                        chast::append_display_driver_lifecycle_store(lifecycle.value,
                            chast::DisplayDriverLifecyclePhase::RemoveIntent, stopped, &error),
                    "durable remove effect fixture advances the lifecycle through confirmed stop");
            }
            effect.lifecycle_store = lifecycle.value;
        }
        if (action == chast::DisplayDriverAction::Install) {
            chast::VirtualDisplayInstallRecord previous;
            previous.package_version = "old-version";
            previous.package_sha256 = std::string(64, 'b');
            previous.installed_at = "2024-01-01T00:00:00Z";
            previous.owned = false;
            effect.install_metadata.previous_present = true;
            effect.install_metadata.previous_record_json = chast::virtual_display_install_json(previous);
            chast::VirtualDisplayInstallRecord resulting;
            resulting.package_version = "test-version";
            resulting.package_sha256 = std::string(64, 'a');
            resulting.installed_at = "2026-11-29T00:00:00Z";
            resulting.transaction_id = std::string(32, '1');
            resulting.owned = true;
            effect.install_metadata.transaction_id = resulting.transaction_id;
            effect.install_metadata.package_sha256 = resulting.package_sha256;
            effect.install_metadata.resulting_record_json = chast::virtual_display_install_json(resulting);
        }
    }
    const auto exe = executable();
    const bool ok = chast::run_display_installer(exe,
        {L"--fake", process_timeout ? L"timeout" : scenario == L"nonzero" ? L"nonzero" : L"success", L"spaced argument", L"quoted \"argument\"", L"C:\\trailing path\\"},
        L"", process_timeout ? 100 : 7000, &code, &error, *lease, {reinterpret_cast<uintptr_t>(package.value)}, exe, nullptr, &effect);
    if (ok && code == 0 && lifecycle.value && lifecycle.value != INVALID_HANDLE_VALUE) {
        if (action == chast::DisplayDriverAction::Stop) {
            require(chast::append_display_driver_lifecycle_store(lifecycle.value,
                        chast::DisplayDriverLifecyclePhase::StopConfirmed,
                        driver_probe(chast::DisplayDriverAction::Stop, true), &error),
                "successful stop advances the shared lifecycle but intentionally leaves remove pending");
        } else {
            require(chast::append_display_driver_lifecycle_store(lifecycle.value,
                        chast::DisplayDriverLifecyclePhase::RemoveConfirmed,
                        driver_probe(chast::DisplayDriverAction::Remove, true), &error) &&
                    chast::retire_display_driver_lifecycle_store(lifecycle.value, &error),
                "successful remove confirms and retires the shared uninstall lifecycle");
        }
    }
    const bool expected = !timeout && scenario != L"missing-outcome";
    if (ok != expected) std::printf("effect detail: %s\n", error.c_str());
    require(ok == expected, "caller requires both helper exit and its effect completion record");
    if (ok) require(code == (scenario == L"nonzero" ? 17u : 0u), "effect observation never hides a nonzero command exit");
    else require(!error.empty(), "pending or missing effect evidence reports failure");
    if (timeout) require(!lease->share_topology(nullptr) && !chast::display_installer_idle() &&
        chast::DisplayChangeLease::observe().topology,
        "pending effect blocks the old owner's next display command as well as new owners");
    InterlockedExchange(&state->result, ok ? 1 : 0);
    return 0;
}
void effect_scenario(const std::wstring& requested, unsigned index) {
    const bool durable = requested.starts_with(L"durable-");
    const auto name = durable ? requested.substr(8) : requested;
    std::unique_ptr<StoreDirectory> directory;
    if (durable) directory = std::make_unique<StoreDirectory>(index + 100);
    const auto map = L"chast-driver-effect-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(index);
    Mapping mapping(map, true);
    wchar_t temp[MAX_PATH]{}; GetTempPathW(MAX_PATH, temp);
    const auto package = (std::filesystem::path(temp) / (map + L".package")).wstring();
    {
        Handle file; file.value = CreateFileW(package.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create isolated effect package");
    }
    SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", map.c_str());
    SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_FILE", package.c_str());
    Handle parent, guardian;
    struct Cleanup {
        Handle& parent; std::wstring file;
        ~Cleanup() {
            InterlockedExchange(&state->effect_stage, 1);
            InterlockedExchange(&state->release, 1);
            if (parent.value) stop(GetProcessId(parent.value));
            stop(state->installer); stop(state->guardian);
            DeleteFileW(file.c_str());
            SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", nullptr);
            SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_FILE", nullptr);
        }
    } cleanup{parent, package};
    if (name == L"before-launch" || name == L"intent-loss") state->checkpoint = 1;
    if (name == L"missing-outcome") state->checkpoint = 2;
    std::wstring command = L"\"" + executable() + L"\" --effect-owner " + requested;
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
        nullptr, nullptr, &startup, &child) != FALSE, "launch isolated driver effect owner");
    parent.value = child.hProcess; CloseHandle(child.hThread);
    const bool killed = name == L"before-launch" || name.ends_with(L"orphan");
    if (name == L"process-timeout") {
        require(until([] { return state->ready != 0; }) && WaitForSingleObject(parent.value, 3000) == WAIT_OBJECT_0 &&
            state->result == 0 && state->effect_checks == 0 && state->writes == 0 && file_locked(),
            "process timeout preserves the effect obligation before any completion scan");
        InterlockedExchange(&state->release, 1);
    }
    if (name == L"before-launch" || name == L"intent-loss") {
        require(until([] { return state->ready != 0; }), "owner reaches published intent before process creation");
    } else if (name == L"process-timeout") {
        require(until([] { return state->effect_checks != 0; }),
            "orphan helper starts effect confirmation after the timed-out process finally drains");
    } else {
        require(until([&] { return state->effect_checks || WaitForSingleObject(parent.value, 0) == WAIT_OBJECT_0; }) &&
                state->effect_checks, "helper begins effect observation after process tree drain");
    }
    guardian.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, state->guardian);
    require(guardian.value != nullptr, "retain effect guardian handle");
    if (durable) {
        std::string error;
        require(!chast::display_driver_disk_idle() && !chast::recover_display_driver_store(chast::display_driver_pending_path(), &error),
            "durable intent is visible but another process cannot take the live helper's file");
    }
    if (name == L"recover" || name == L"intent-loss") {
        stop(state->guardian); stop(child.dwProcessId);
        require(!chast::display_driver_disk_idle() && !chast::display_installer_idle() &&
            !chast::DisplayChangeLease::topology(nullptr) && file_locked() == false,
            "disk pending survives loss of both owners after package locks are released");
        const auto recover_in_new_process = [&](bool expected) {
            std::wstring recovery = L"\"" + executable() + L"\" --effect-recover " + (expected ? L"yes" : L"no");
            PROCESS_INFORMATION worker{};
            require(CreateProcessW(executable().c_str(), recovery.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                nullptr, nullptr, &startup, &worker), "start a new recovery process without original inherited handles");
            Handle process; process.value = worker.hProcess; CloseHandle(worker.hThread);
            DWORD code = 99;
            require(WaitForSingleObject(process.value, 7000) == WAIT_OBJECT_0 && GetExitCodeProcess(process.value, &code) && code == 0,
                "new process verifies durable recovery decision");
        };
        recover_in_new_process(false);
        InterlockedExchange(&state->effect_stage, 1);
        recover_in_new_process(name == L"recover");
        require(chast::display_driver_disk_idle() == (name == L"recover") &&
            state->writes == (name == L"recover" ? 1 : 0),
            "drained effect can reconcile but unknown execution stays blocked without replay");
        require(state->ownership_commits == (name == L"recover" ? 1 : 0),
            "recovery commits ownership only after a durable confirmed install effect");
        return;
    }
    if (killed) stop(child.dwProcessId);
    if (name.ends_with(L"timeout")) require(WaitForSingleObject(parent.value, 3000) == WAIT_OBJECT_0 && state->result == 0,
        "effect timeout returns while helper continues supervising delayed device changes");
    if (name != L"before-launch" && name != L"missing-outcome") {
        require(state->writes == 1 && !chast::display_installer_idle() &&
            !chast::DisplayChangeLease::topology(nullptr) &&
            !chast::DisplayChangeLease::mode(L"effect-test-output", nullptr) && file_locked(),
            "drained process does not release package or recovery exclusion before device effect");
        if (name == L"incomplete" || name == L"external") {
            const auto checks = state->effect_checks;
            InterlockedExchange(&state->effect_stage, name == L"incomplete" ? 2 : 3);
            require(until([&] { return state->effect_checks > checks + 1; }) && !state->effect_observed &&
                WaitForSingleObject(guardian.value, 0) == WAIT_TIMEOUT && file_locked(),
                "incomplete scans and ambiguous external additions preserve pending ownership");
        }
        InterlockedExchange(&state->effect_stage, 1);
    }
    if (name == L"missing-outcome") InterlockedExchange(&state->effect_stage, 1);
    require(WaitForSingleObject(guardian.value, 7000) == WAIT_OBJECT_0, "effect helper exits after independent confirmation or proved no launch");
    require(WaitForSingleObject(parent.value, 10000) == WAIT_OBJECT_0, "effect owner ends");
    if (!killed) { DWORD code = 99; require(GetExitCodeProcess(parent.value, &code) && code == 0, "owner verifies effect result"); }
    require(state->effect_observed == (name == L"missing-outcome" ? 0 : name == L"before-launch" ? 1 : 2),
        "observed effect and proved no-launch have distinct completion records");
    const bool write_count_ok = state->writes == (name == L"before-launch" ? 0 : 1);
    const bool lifecycle_still_pending = durable && name.starts_with(L"stop");
    const bool released = lifecycle_still_pending
        ? until([] { return installer_tree_drained() && !chast::display_driver_disk_idle() &&
            !chast::DisplayChangeLease::topology(nullptr); })
        : until([] { return chast::display_installer_idle() && chast::DisplayChangeLease::topology(nullptr) != nullptr; });
    const bool package_unlocked = !file_locked();
    if (!write_count_ok || !released || !package_unlocked)
        std::printf("completion state: writes=%ld released=%d package_unlocked=%d\n",
            state->writes, released, package_unlocked);
    require(write_count_ok && released && package_unlocked,
        lifecycle_still_pending
            ? "confirmed stop keeps the partial uninstall blocked after releasing process resources"
            : "completion releases all simulated device-effect resources without extra commands");
    if (durable) require(GetFileAttributesW((chast::display_driver_pending_path() + L".last").c_str()) != INVALID_FILE_ATTRIBUTES,
        "independent helper durably retains its terminal result");
    if (durable) {
        const bool is_install = !name.starts_with(L"stop") && !name.starts_with(L"remove");
        const bool expected_commit = is_install &&
            (name == L"success" || name == L"orphan" || name == L"timeout");
        require(state->ownership_commits == (expected_commit ? 1 : 0),
            "helper commits install ownership exactly once after terminal effect confirmation");
    }
}
}
#include "display_desktop_compensation_tests.h"
#include "display_compensation_finalization_tests.h"
#define process_is_elevated_administrator ::store_administrator
#include "../src/win/display_driver_compensation_run.cc"
#undef process_is_elevated_administrator
#include "display_compensation_run_tests.h"
#include "display_compensation_binding_tests.h"
#include "display_recovery_coordinator_tests.h"
#include "display_recovery_coordinator_planner_tests.h"
#include "display_recovery_coordinator_verify_tests.h"
#include "display_recovery_coordinator_execute_tests.h"
int wmain(int argc, wchar_t** argv) {
    try {
        if (argc > 1 && std::wstring(argv[1]) == L"--recovery-coordinator-mode-crash-worker") {
            return display_recovery_coordinator_mode_crash_worker(argc, argv);
        }
        if (argc > 1 && std::wstring(argv[1]) == L"--recovery-coordinator-job-close-wait-worker") {
            return display_recovery_coordinator_job_close_wait_worker(argc, argv);
        }
        if (argc > 1 && std::wstring(argv[1]) == L"--recovery-coordinator-crash-owner") {
            return display_recovery_coordinator_crash_owner(argc, argv);
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-coordinator-plan-tests") {
            display_recovery_coordinator_plan_tests(); return 0;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-coordinator-planner-tests") {
            display_recovery_coordinator_planner_tests(); return 0;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-coordinator-verify-tests") {
            display_recovery_coordinator_verify_tests(); return 0;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-coordinator-execute-tests") {
            display_recovery_coordinator_execute_tests(); return 0;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-coordinator-helper-handoff-tests") {
            return display_recovery_coordinator_helper_handoff_tests();
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-coordinator-mode-handoff-tests") {
            return display_recovery_coordinator_mode_handoff_tests();
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-coordinator-job-close-tests") {
            display_recovery_coordinator_job_close_tests(); return 0;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-coordinator-helper-timeout-tests") {
            display_recovery_coordinator_helper_timeout_tests(); return 0;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-coordinator-crash-takeover-tests") {
            display_recovery_coordinator_crash_takeover_tests(); return 0;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-coordinator-journal-tests") {
            display_recovery_coordinator_journal_tests(); return 0;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-coordinator-store-tests") {
            display_recovery_coordinator_store_tests(); return 0;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-coordinator-approval-tests") {
            display_recovery_coordinator_approval_tests(); return 0;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--compensation-run-tests") {
            compensation_run_tests(); compensation_desktop_coordination_tests(); compensation_binding_tests();
            recovery_reservation_tests(); display_recovery_coordinator_plan_tests();
            display_recovery_coordinator_planner_tests();
            display_recovery_coordinator_journal_tests(); display_recovery_coordinator_store_tests();
            display_recovery_coordinator_approval_tests(); return 0;
        }
        if (argc == 5 && std::wstring(argv[1]) == L"--recovery-reservation-owner")
            return recovery_reservation_owner(argc, argv);
        if (argc == 2 && std::wstring(argv[1]) == L"--recovery-installer-blocker")
            return recovery_installer_blocker();
        if (argc == 2 && std::wstring(argv[1]) == L"--compensation-finalization-tests") { finalization_tests(); finalization_process_tests(); return 0; }
        if (argc == 3 && std::wstring(argv[1]) == L"--finalization-owner") return finalization_owner(static_cast<unsigned>(std::stoul(argv[2])));
        if (argc == 3 && std::wstring(argv[1]) == L"--finalization-resume") {
            std::string operation; for (const wchar_t* c = argv[2]; *c; ++c) operation.push_back(static_cast<char>(*c));
            compensation_context_reader = [](auto&, std::string*) -> bool { throw std::runtime_error("metadata recovery must not read boot or desktop"); };
            chast::DisplayDriverCompensationFinalization result; std::string error;
            require(chast::resume_display_driver_compensation_finalization(operation, result, &error) && result.retired, "fresh process resumes original rollback metadata"); return 0;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--desktop-compensation-tests") {
            desktop_result_tests(); desktop_execution_tests(); desktop_execution_chain_test(); return 0;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--desktop-execution-owner") return desktop_execution_owner();
        if (argc == 2 && std::wstring(argv[1]) == L"--desktop-action-descendant") {
            Mapping map(map_name(), false); InterlockedExchange(&state->checkpoint, 2);
            require(until([] { return state->release != 0; }), "runner releases only the desktop descendant");
            InterlockedExchange(&state->desktop_effect, 1); InterlockedIncrement(&state->writes); return 0;
        }
        if (argc > 1 && std::wstring(argv[1]) == L"--compensation-desktop-worker") {
            Mapping map(map_name(), false); execution_test_mode = true;
            HANDLE lifecycle = nullptr, compensation = nullptr;
            require(argc > 8 && chast::compensation_execution_detail::inherited_handle(argv[5], lifecycle) &&
                chast::compensation_execution_detail::inherited_handle(argv[6], compensation), "desktop worker receives isolated inherited journals");
            chast::DisplayDriverLifecycleState original; chast::DisplayDriverCompensationState intent;
            require(chast::load_display_driver_lifecycle_store(lifecycle, original, nullptr) &&
                chast::load_display_driver_compensation_store(compensation, lifecycle, intent, nullptr), "initialize desktop OS substitutes from the exact intent");
            layout_boundary = {}; layout_boundary.runtime = original.restore_baseline.adapters;
            require(chast::decode_display_uninstall_topology(original.restore_baseline.topology, layout_boundary.wanted, nullptr), "decode original desktop fixture");
            compensation_live_context = layout_boundary.wanted.desktop;
            session_readers = {}; session_readers.observed = intent.observation;
            layout_boundary.all = layout_boundary.wanted.layout;
            if (layout_boundary.all.paths.size() > 1) {
                auto& path = layout_boundary.all.paths[1]; path.flags = 0;
                path.sourceInfo.modeInfoIdx = path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
            }
            if (state->desktop_case == 114) layout_boundary.fault = "submit-failed";
            if (state->desktop_case == 116) layout_boundary.fault = "validation-failed";
            if (state->desktop_case == 135) layout_boundary.fault = "validation-context";
            if (state->desktop_case == 136) layout_boundary.fault = "query-failed";
            Handle retained;
            if ((state->desktop_case >= 118 && state->desktop_case <= 121) || state->desktop_case == 133 || state->desktop_case == 134) {
                HANDLE result = nullptr;
                require(chast::compensation_execution_detail::inherited_handle(argv[4], result) &&
                    DuplicateHandle(GetCurrentProcess(), result, GetCurrentProcess(), &retained.value, 0, FALSE, DUPLICATE_SAME_ACCESS),
                    "retain only the isolated desktop receipt for corruption");
            }
            const int code = chast::run_display_driver_compensation_worker(argc, argv);
            if (retained.value) {
                auto* action = static_cast<chast::compensation_execution_detail::ActionRecord*>(MapViewOfFile(retained.value, FILE_MAP_WRITE, 0, 0,
                    sizeof(chast::compensation_execution_detail::ActionRecord)));
                require(action != nullptr, "map only the returned desktop receipt");
                if (state->desktop_case == 118) ++action->sequence;
                if (state->desktop_case == 119) action->phase = chast::DisplayDriverCompensationPhase::OutputsIntent;
                if (state->desktop_case == 120) action->submission = 999;
                if (state->desktop_case == 133) action->flags_known = 1;
                if (state->desktop_case == 134) action->submission = UINT(chast::DisplayLayoutRestoreSubmission::Submitted);
                UnmapViewOfFile(action);
            }
            return state->desktop_case == 121 ? 9 : code;
        }
        if (argc == 2 && std::wstring(argv[1]) == L"--compensation-execution-owner") return execution_owner();
        if (argc == 2 && std::wstring(argv[1]) == L"--compensation-action-descendant") {
            Mapping map(map_name(), false);
            InterlockedExchange(&state->checkpoint, 2);
            require(until([] { return state->release != 0; }), "runner releases the job-inheriting adapter descendant");
            InterlockedOr(&state->runtime_mask, 1); InterlockedIncrement(&state->writes); return 0;
        }
        if (argc > 1 && std::wstring(argv[1]) == L"--compensation-adapter-worker") {
            Mapping map(map_name(), false); execution_test_mode = true;
            HANDLE lifecycle = nullptr, compensation = nullptr;
            require(argc > 8 && chast::compensation_execution_detail::inherited_handle(argv[5], lifecycle) &&
                chast::compensation_execution_detail::inherited_handle(argv[6], compensation), "worker receives only inherited isolated journals");
            chast::DisplayDriverLifecycleState original; chast::DisplayDriverCompensationState intent; chast::DisplayUninstallTopology desktop;
            require(chast::load_display_driver_lifecycle_store(lifecycle, original, nullptr) &&
                chast::load_display_driver_compensation_store(compensation, lifecycle, intent, nullptr) &&
                chast::decode_display_uninstall_topology(original.restore_baseline.topology, desktop, nullptr), "initialize only fixture OS substitutions for the real worker protocol");
            compensation_live_context = desktop.desktop;
            session_readers = {}; session_readers.observed = intent.observation;
            execution_target_index = intent.adapter_index;
            require(execution_target_index < original.restore_baseline.adapters.size(), "worker fixture has a bounded exact adapter index");
            adapter_boundary = {}; adapter_boundary.instance = original.restore_baseline.adapters[execution_target_index].instance;
            if (state->compensation_case == 14) adapter_boundary.fault = "submit";
            if (state->compensation_case == 15) adapter_boundary.fault = "reboot";
            if (state->compensation_case == 16) adapter_boundary.fault = "result-unknown";
            if (state->compensation_case == 23) ++compensation_live_context.boot_id;
            if (state->compensation_case == 30) session_readers.failure = "runtime-failure";
            if (state->compensation_case == 32) adapter_boundary.fault = "submit-reboot";
            if (state->compensation_case == 37) adapter_boundary.fault = "submit-result-unknown";
            if (state->compensation_case == 18) {
                HANDLE result = nullptr;
                require(chast::compensation_execution_detail::inherited_handle(argv[4], result), "open only the inherited isolated worker binding");
                auto* action = static_cast<chast::compensation_execution_detail::ActionRecord*>(MapViewOfFile(result, FILE_MAP_WRITE, 0, 0,
                    sizeof(chast::compensation_execution_detail::ActionRecord)));
                require(action != nullptr, "map bounded test worker binding"); ++action->sequence; UnmapViewOfFile(action);
            }
            if (state->compensation_case == 29 || state->compensation_case == 34 || state->compensation_case == 35 || state->compensation_case == 36) {
                // Real protocol, fake worker: corrupt its returned decision only
                // after the worker has completed its last journal read.
                HANDLE result = nullptr, retained = nullptr;
                require(chast::compensation_execution_detail::inherited_handle(argv[4], result) &&
                    DuplicateHandle(GetCurrentProcess(), result, GetCurrentProcess(), &retained, 0, FALSE, DUPLICATE_SAME_ACCESS),
                    "retain only the isolated shared result for a forged completion test");
                Handle held; held.value = retained;
                const int code = chast::run_display_driver_compensation_worker(argc, argv);
                auto* action = static_cast<chast::compensation_execution_detail::ActionRecord*>(MapViewOfFile(retained, FILE_MAP_WRITE, 0, 0,
                    sizeof(chast::compensation_execution_detail::ActionRecord)));
                require(action != nullptr, "map returned fixture completion record");
                if (state->compensation_case == 29) ++action->sequence;
                if (state->compensation_case == 34) action->flags_known = 2;
                if (state->compensation_case == 35) action->submission = 999;
                UnmapViewOfFile(action);
                return state->compensation_case == 36 ? 9 : code;
            }
            return chast::run_display_driver_compensation_worker(argc, argv);
        }
        if (argc > 1 && std::wstring(argv[1]) == L"--custody-invalid-version") return 2;
        if (argc > 1 && std::wstring(argv[1]) == L"--compensation-custody") {
            Mapping map(map_name(), false); InterlockedExchange(&state->guardian, GetCurrentProcessId());
            if (state->effect_stage == 5) Sleep(15500);
            HANDLE lifecycle = nullptr;
            require(argc > 9 && chast::compensation_guard_detail::parse_inherited(argv[7], lifecycle), "custody child receives an inherited source journal");
            chast::DisplayDriverLifecycleState original; chast::DisplayUninstallTopology desktop;
            require(chast::load_display_driver_lifecycle_store(lifecycle, original, nullptr) &&
                chast::decode_display_uninstall_topology(original.restore_baseline.topology, desktop, nullptr),
                "load only inherited isolated context for helper OS-boundary substitution");
            compensation_live_context = desktop.desktop;
            if (state->compensation_case || state->desktop_case) {
                execution_test_mode = true;
                HANDLE compensation = nullptr; chast::DisplayDriverCompensationState record;
                require(chast::compensation_guard_detail::parse_inherited(argv[8], compensation) &&
                    chast::load_display_driver_compensation_store(compensation, lifecycle, record, nullptr),
                    "execution coordinator initializes simulated observations from its inherited journal");
                session_readers = {}; session_readers.observed = record.observation;
            }
            if (state->effect_stage == 4 && !state->compensation_case && !state->desktop_case)
                ++compensation_live_context.boot_id;
            std::wstring altered;
            if (state->effect_stage == 8) argv[5] = argv[4]; // duplicate Ready/Release values
            if (state->effect_stage == 9) {
                HANDLE event = nullptr, alias = nullptr;
                require(chast::compensation_guard_detail::parse_inherited(argv[4], event) &&
                    DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &alias, 0, TRUE, DUPLICATE_SAME_ACCESS),
                    "make distinct inherited handles to one isolated event object");
                altered = std::to_wstring(reinterpret_cast<uintptr_t>(alias)); argv[5] = altered.data();
            }
            if (state->effect_stage == 10) {
                HANDLE topology = nullptr;
                require(chast::compensation_guard_detail::parse_inherited(argv[9], topology) &&
                    SetHandleInformation(topology, HANDLE_FLAG_INHERIT, 0), "clear the isolated topology capability inheritance");
            }
            if (state->effect_stage == 11 || state->effect_stage == 12) {
                SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
                HANDLE replacement = state->effect_stage == 11 ? CreateMutexW(&security, FALSE, nullptr) : CreateJobObjectW(&security, nullptr);
                require(replacement != nullptr, "create only an isolated unrelated custody object");
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{}; limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                if (state->effect_stage == 12) require(SetInformationJobObject(replacement, JobObjectExtendedLimitInformation, &limits, sizeof(limits)),
                    "unrelated test job has the same limits but a different identity");
                altered = std::to_wstring(reinterpret_cast<uintptr_t>(replacement)); argv[state->effect_stage == 11 ? 9 : 3] = altered.data();
            }
            return chast::run_display_driver_compensation_guard(argc, argv);
        }
        if (argc == 3 && std::wstring(argv[1]) == L"--custody-owner") return custody_owner(argv[2]);
        if (argc == 3 && std::wstring(argv[1]) == L"--custody-worker") return custody_worker(argv[2]);
        if (argc >= 2 && (std::wstring(argv[1]) == L"--installer" || std::wstring(argv[1]) == L"--installer-growth" ||
                         std::wstring(argv[1]) == L"--installer-driver" || std::wstring(argv[1]) == L"--installer-driver-file")) {
            Mapping map(map_name(), false); InterlockedExchange(&state->guardian, GetCurrentProcessId());
            return chast::run_display_installer_guard(argc, argv);
        }
        if (argc == 3 && std::wstring(argv[1]) == L"--owner") return owner(argv[2]);
        if (argc == 3 && std::wstring(argv[1]) == L"--effect-owner") return effect_owner(argv[2]);
        if (argc == 3 && std::wstring(argv[1]) == L"--effect-recover") {
            Mapping map(map_name(), false); std::string error;
            Handle pending;
            pending.value = CreateFileW(chast::display_driver_pending_path().c_str(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            chast::DisplayDriverEffectJournal saved;
            require(pending.value != INVALID_HANDLE_VALUE &&
                chast::load_display_driver_store(pending.value, saved, &error),
                "fresh recovery process reads the pending driver action before reconciling it");
            CloseHandle(pending.value); pending.value = nullptr;
            const bool done = chast::recover_display_driver_store(chast::display_driver_pending_path(), &error,
                [&] { return driver_probe(saved.action, state->effect_stage == 1); },
                [&](const auto&, std::string*) { return state->effect_stage == 1; });
            require(done == (std::wstring(argv[2]) == L"yes"), "fresh process accepts only proved durable completion");
            return 0;
        }
        if (argc >= 2 && std::wstring(argv[1]) == L"--fake") return fake(argc, argv);
        if (argc == 2 && std::wstring(argv[1]) == L"--descendant") {
            Mapping map(map_name(), false); InterlockedExchange(&state->descendant, GetCurrentProcessId());
            require(!chast::display_installer_idle(), "descendant inherits installer job membership");
            InterlockedExchange(&state->ready, 1);
            require(until([] { return state->release != 0; }), "supervisor releases the fake descendant");
            InterlockedIncrement(&state->writes); return 0;
        }
        if (argc != 1) { std::printf("unknown display installer test selector\n"); return 2; }
        store_tests();
        lifecycle_store_tests();
        uninstall_desktop_tests();
        restore_baseline_tests();
        compensation_store_tests();
        compensation_context_tests();
        compensation_interactive_desktop_tests();
        compensation_preparation_tests();
        adapter_restore_tests();
        adapter_restore_effect_tests();
        compensation_result_store_tests();
        compensation_result_reopen_tests();
        layout_restore_tests();
        layout_restore_effect_tests();
        compensation_custody_rejection_tests();
        compensation_custody_tests();
        compensation_execution_tests();
        unsigned count = 0;
        for (const auto* name : {L"success", L"nonzero", L"missing-helper", L"missing-installer", L"no-package",
                L"wrong-capability", L"before-launch", L"orphan", L"timeout", L"descendant", L"descendant-orphan", L"guardian-crash",
                L"guardian-only", L"container-orphan", L"growth-success", L"growth-before-launch", L"growth-orphan",
                L"growth-timeout", L"growth-guardian-only", L"uninstall-success", L"uninstall-nonzero",
                L"uninstall-timeout", L"uninstall-descendant", L"uninstall-orphan", L"uninstall-guardian-only",
                L"uninstall-missing-helper", L"uninstall-durable-remove-timeout", L"install-success", L"install-timeout"}) {
            std::printf("\ninstaller supervision %ls\n", name); scenario(name, ++count);
        }
        std::printf("display installer process scenarios: %u/%u PASS\n", count, count);
        unsigned effects = 0;
        for (const auto* name : {L"success", L"timeout", L"orphan", L"before-launch", L"nonzero", L"stop", L"remove",
                               L"incomplete", L"external", L"missing-outcome", L"stop-orphan", L"remove-orphan",
                               L"stop-timeout", L"remove-timeout", L"process-timeout", L"durable-success", L"durable-orphan",
                               L"durable-before-launch", L"durable-timeout", L"durable-stop", L"durable-remove",
                               L"durable-recover", L"durable-intent-loss"}) {
            std::printf("\ndriver effect %ls\n", name); effect_scenario(name, ++effects);
        }
        std::printf("driver effect process scenarios: %u/%u PASS\n", effects, effects); return 0;
    } catch (const std::exception& error) { std::printf("FAIL %s\n", error.what()); return 1; }
}
