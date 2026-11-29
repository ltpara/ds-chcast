#include "win/display_installer.h"
#include "win/display_growth.h"
#include "win/display_topology_store.h"
#include "win/display_driver_store.h"
#include "win/display_driver_lifecycle_store.h"
#include <algorithm>
#include <filesystem>
#include <limits>
#include <cstring>

namespace chast {
namespace {
bool fail(std::string* error, const std::string& message) {
    if (error) *error = message;
    return false;
}
struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct Attributes {
    std::vector<BYTE> bytes;
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
    ~Attributes() { if (list) DeleteProcThreadAttributeList(list); }
    bool init(DWORD count) {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, count, 0, &size);
        bytes.resize(size);
        auto* storage = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(bytes.data());
        if (!InitializeProcThreadAttributeList(storage, count, 0, &size)) return false;
        list = storage; return true;
    }
    bool set(DWORD_PTR kind, void* value, SIZE_T size) {
        return UpdateProcThreadAttribute(list, 0, kind, value, size, nullptr, nullptr) != FALSE;
    }
};
std::wstring quote(const std::wstring& value) {
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t c : value) {
        if (c == L'\\') { ++slashes; continue; }
        out.append(slashes * (c == L'\"' ? 2 : 1), L'\\'); slashes = 0;
        if (c == L'\"') out += L'\\';
        out += c;
    }
    out.append(slashes * 2, L'\\'); out += L'\"'; return out;
}
std::wstring helper_path() {
    wchar_t path[32768]{};
    const auto size = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    return !size || size >= std::size(path) ? std::wstring() :
        (std::filesystem::path(path).parent_path() / L"chast-display-guard.exe").wstring();
}
bool active_processes(HANDLE job, DWORD& count) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr)) return false;
    count = info.ActiveProcesses; return true;
}
bool parse_handle(const wchar_t* value, HANDLE& handle) {
    if (!value || !*value) return false;
    uintptr_t parsed = 0;
    for (const auto* p = value; *p; ++p) {
        if (*p < L'0' || *p > L'9' || parsed > (std::numeric_limits<uintptr_t>::max() - (*p - L'0')) / 10) return false;
        parsed = parsed * 10 + (*p - L'0');
    }
    if (!parsed || parsed == std::numeric_limits<uintptr_t>::max()) return false;
    handle = reinterpret_cast<HANDLE>(parsed);
    DWORD flags = 0; return GetHandleInformation(handle, &flags) != FALSE;
}
} // namespace

bool run_display_installer(const std::wstring& executable, const std::vector<std::wstring>& arguments,
    const std::wstring& directory, DWORD timeout_ms, DWORD* exit_code, std::string* error,
    const DisplayChangeLease& owner, const std::vector<uintptr_t>& package_handles, const std::wstring& helper,
    const VirtualDisplayProbe* growth_before, const DisplayDriverEffectRequest* driver_effect,
    bool growth_adding) {
    if (error) error->clear();
    if (exit_code) *exit_code = 1;
    if (executable.empty() || !timeout_ms || !exit_code || package_handles.empty() || package_handles.size() > 96 ||
        (growth_before && driver_effect) ||
        (driver_effect && driver_effect->lifecycle_store && driver_effect->durable_path.empty()))
        return fail(error, "invalid display installer launch request");
    if (driver_effect && driver_effect->lifecycle_store &&
        !validate_display_driver_lifecycle_capability(driver_effect->lifecycle_store,
            driver_effect->lifecycle_operation_id, driver_effect->action, error)) return false;
    auto lease = driver_effect && driver_effect->lifecycle_store
        ? owner.share_topology_for_driver_lifecycle(error)
        : owner.share_topology(error);
    if (!lease) return false;
    DisplayGrowthJournal* growth = nullptr;
    struct Unmap { DisplayGrowthJournal*& p; ~Unmap() { if (p) UnmapViewOfFile(p); } } unmap{growth};
    LONG growth_index = 0;
    if (growth_before) {
        growth = static_cast<DisplayGrowthJournal*>(MapViewOfFile(lease->growth_journal(), FILE_MAP_READ | FILE_MAP_WRITE,
                                                                0, 0, sizeof(DisplayGrowthJournal)));
        if (!growth || !prepare_display_growth_step(*growth, *growth_before, growth_index, error, growth_adding))
            return fail(error, "display growth requires an armed topology journal");
        if (!append_display_topology_record(lease->topology_store(), DisplayTopologyRecordKind::Growth,
                                            growth, sizeof(*growth), error)) return false;
    }
    Handle driver_section, driver_pending, driver_store;
    DisplayDriverEffectJournal* driver = nullptr;
    struct DriverUnmap { DisplayDriverEffectJournal*& p; ~DriverUnmap() { if (p) UnmapViewOfFile(p); } } driver_unmap{driver};
    if (driver_effect) {
        driver_section.value = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                                  sizeof(DisplayDriverEffectJournal), nullptr);
        if (driver_section.value) driver = static_cast<DisplayDriverEffectJournal*>(MapViewOfFile(driver_section.value,
            FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(DisplayDriverEffectJournal)));
        if (!driver || !prepare_display_driver_effect(*driver, *driver_effect, error))
            return fail(error, "cannot retain the driver effect baseline");
        driver_pending.value = CreateEventW(nullptr, TRUE, FALSE, display_driver_pending_name);
        if (!driver_pending.value || GetLastError() == ERROR_ALREADY_EXISTS)
            return fail(error, "another driver effect is still pending");
        if (!driver_effect->durable_path.empty()) {
            const auto* install = driver_effect->install_metadata.transaction_id.empty()
                ? nullptr : &driver_effect->install_metadata;
            driver_store.value = create_display_driver_store(driver_effect->durable_path, *driver, error, install,
                driver_effect->lifecycle_store, driver_effect->lifecycle_operation_id);
            if (driver_store.value == INVALID_HANDLE_VALUE) return false;
        }
    }
    Handle job;
    job.value = CreateJobObjectW(nullptr, display_installer_job_name);
    const auto job_error = GetLastError();
    if (!job.value || job_error == ERROR_ALREADY_EXISTS)
        return fail(error, "another display installer job is still retained");
    // The guardian keeps this job open after caller death/timeouts. If both
    // supervisors disappear, terminate the tree rather than abandon live
    // installer code. Normal orphan draining does not kill the installer.
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return fail(error, "cannot constrain the display installer process tree");
    Handle parent, ready, done, guardian;
    parent.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId());
    ready.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    done.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!parent.value || !ready.value || !done.value) return fail(error, "cannot create display installer supervision handles");
    struct Notify { HANDLE event; ~Notify() { SetEvent(event); } } notify{done.value};
    std::vector<HANDLE> originals = {parent.value, job.value, ready.value, done.value, lease->handles()[0]};
    std::vector<DWORD> rights = {SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, JOB_OBJECT_QUERY,
                               EVENT_MODIFY_STATE, SYNCHRONIZE, SYNCHRONIZE};
    if (growth) {
        originals.push_back(lease->growth_journal()); rights.push_back(FILE_MAP_READ | FILE_MAP_WRITE);
        originals.push_back(lease->topology_store()); rights.push_back(
            GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES);
    }
    if (driver) {
        originals.push_back(driver_section.value); rights.push_back(FILE_MAP_READ | FILE_MAP_WRITE);
        originals.push_back(driver_pending.value); rights.push_back(SYNCHRONIZE);
        if (driver_store.value) { originals.push_back(driver_store.value); rights.push_back(0); }
        if (driver_effect->lifecycle_store) {
            originals.push_back(driver_effect->lifecycle_store);
            rights.push_back(0);
        }
    }
    const size_t control_handles = originals.size();
    for (uintptr_t value : package_handles) {
        auto handle = reinterpret_cast<HANDLE>(value);
        if (GetFileType(handle) != FILE_TYPE_DISK) return fail(error, "invalid retained display driver package handle");
        originals.push_back(handle); rights.push_back(0);
    }
    std::vector<Handle> copies(originals.size());
    std::vector<HANDLE> inherited(originals.size());
    for (size_t i = 0; i < originals.size(); ++i) {
        if (!DuplicateHandle(GetCurrentProcess(), originals[i], GetCurrentProcess(), &copies[i].value,
            rights[i], TRUE, i < control_handles && originals[i] != driver_store.value ? 0 : DUPLICATE_SAME_ACCESS))
            return fail(error, "cannot retain display installer handles");
        inherited[i] = copies[i].value;
    }
    const auto guard_exe = helper.empty() ? helper_path() : helper;
    std::wstring command = quote(guard_exe) + (growth ? L" --installer-growth" : driver_store.value ? L" --installer-driver-file" :
        driver ? L" --installer-driver" : L" --installer");
    for (HANDLE handle : inherited) command += L" " + std::to_wstring(reinterpret_cast<uintptr_t>(handle));
    Attributes guard_attributes;
    if (!guard_attributes.init(1) || !guard_attributes.set(PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        inherited.data(), inherited.size() * sizeof(HANDLE))) return fail(error, "cannot initialize installer guardian attributes");
    STARTUPINFOEXW startup{}; startup.StartupInfo.cb = sizeof(startup); startup.lpAttributeList = guard_attributes.list;
    PROCESS_INFORMATION child{};
    BOOL in_job = FALSE;
    if (!IsProcessInJob(GetCurrentProcess(), nullptr, &in_job)) return fail(error, "cannot verify installer caller job membership");
    if (!CreateProcessW(guard_exe.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | (in_job ? CREATE_BREAKAWAY_FROM_JOB : 0),
        nullptr, nullptr, &startup.StartupInfo, &child))
        return fail(error, "cannot launch installer guardian (" + std::to_string(GetLastError()) + ")");
    guardian.value = child.hProcess; CloseHandle(child.hThread);
    HANDLE startup_waits[] = {ready.value, guardian.value};
    if (WaitForMultipleObjects(2, startup_waits, FALSE, 5000) != WAIT_OBJECT_0)
        return fail(error, "installer guardian did not acknowledge retained handles");
    Attributes installer_attributes;
    if (!installer_attributes.init(1) || !installer_attributes.set(PROC_THREAD_ATTRIBUTE_JOB_LIST, &job.value, sizeof(HANDLE)))
        return fail(error, "cannot assign the display installer job atomically");
    startup.lpAttributeList = installer_attributes.list;
    command = quote(executable);
    for (const auto& argument : arguments) command += L" " + quote(argument);
    if (WaitForSingleObject(guardian.value, 0) != WAIT_TIMEOUT)
        return fail(error, "installer guardian exited before launch");
    if (growth) {
        InterlockedExchange(&growth->count, growth_index + 1);
        if (!append_display_topology_record(lease->topology_store(), DisplayTopologyRecordKind::Growth,
                                            growth, sizeof(*growth), error)) return false;
    }
    if (driver) InterlockedExchange(&driver->execution, 1);
    if (driver_store.value && !append_display_driver_store(driver_store.value, *driver, error)) return false;
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | (in_job ? CREATE_BREAKAWAY_FROM_JOB : 0),
        nullptr, directory.empty() ? nullptr : directory.c_str(),
        &startup.StartupInfo, &child)) {
        const auto code = GetLastError();
        if (growth) {
            InterlockedExchange(&growth->steps[growth_index].execution, 1);
            append_display_topology_record(lease->topology_store(), DisplayTopologyRecordKind::Growth,
                                           growth, sizeof(*growth), nullptr);
        }
        if (driver) InterlockedExchange(&driver->execution, 2);
        return fail(error, "cannot launch display installer (" + std::to_string(code) + ")");
    }
    Handle installer; installer.value = child.hProcess; CloseHandle(child.hThread);
    const auto deadline = GetTickCount64() + timeout_ms;
    DWORD active = 0;
    bool guardian_lost = false;
    for (;;) {
        if (!active_processes(job.value, active)) return fail(error, "cannot verify display installer descendants");
        if (!active) break;
        if (!guardian_lost && WaitForSingleObject(guardian.value, 0) == WAIT_OBJECT_0) {
            guardian_lost = true;
            if (!TerminateJobObject(job.value, 1))
                return fail(error, "installer guardian exited; closing the job terminates the remaining process tree");
        }
        if (GetTickCount64() >= deadline)
            return fail(error, guardian_lost ? "installer guardian exited before the process tree finished terminating" :
                "display installer timed out; supervision and recovery exclusion remain active until all processes exit");
        Sleep(20);
    }
    if (growth) {
        InterlockedExchange(&growth->steps[growth_index].execution, 2);
        if (!append_display_topology_record(lease->topology_store(), DisplayTopologyRecordKind::Growth,
                                            growth, sizeof(*growth), error)) return false;
    }
    if (driver) InterlockedExchange(&driver->execution, 3);
    if (guardian_lost) return fail(error, "installer guardian exited before completion; its process tree was terminated");
    if (WaitForSingleObject(installer.value, 0) != WAIT_OBJECT_0 || !GetExitCodeProcess(installer.value, exit_code))
        return fail(error, "cannot read the completed display installer result");
    SetEvent(done.value);
    DWORD guard_code = 1;
    const auto guard_wait = WaitForSingleObject(guardian.value, driver_effect ? driver_effect->timeout_ms : 3000);
    if (guard_wait != WAIT_OBJECT_0 ||
        !GetExitCodeProcess(guardian.value, &guard_code) || guard_code != 0)
        return fail(error, driver ? guard_wait == WAIT_TIMEOUT ? "driver effect remains pending in the independent helper" :
                    "driver effect helper exited or could not be inspected; completion is unknown" :
                    "installer completed but guardian release was not confirmed");
    if (driver && (!valid_display_driver_effect(*driver) || InterlockedCompareExchange(&driver->outcome, 0, 0) != 2))
        return fail(error, "driver effect completion was not recorded");
    return true;
}

int run_display_installer_guard(int argc, wchar_t** argv) {
    const bool growth_mode = argc > 1 && std::wstring(argv[1]) == L"--installer-growth";
    const bool file_mode = argc > 1 && std::wstring(argv[1]) == L"--installer-driver-file";
    const bool driver_mode = file_mode || (argc > 1 && std::wstring(argv[1]) == L"--installer-driver");
    if (argc < (file_mode ? 11 : driver_mode ? 10 : growth_mode ? 10 : 8) || argc > (file_mode ? 107 : driver_mode ? 105 : growth_mode ? 105 : 103) ||
        (!driver_mode && !growth_mode && std::wstring(argv[1]) != L"--installer")) return 2;
    std::vector<Handle> handles(static_cast<size_t>(argc - 2));
    for (size_t i = 0; i < handles.size(); ++i) {
        if (!parse_handle(argv[i + 2], handles[i].value)) return 2;
        for (size_t j = 0; j < i; ++j) if (handles[j].value == handles[i].value) { handles[i].value = nullptr; return 2; }
    }
    DWORD parent_session = 0, own_session = 0, active = 0;
    const auto parent_pid = GetProcessId(handles[0].value);
    if (!parent_pid || !ProcessIdToSessionId(parent_pid, &parent_session) ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &own_session) || parent_session != own_session ||
        !active_processes(handles[1].value, active)) return 3;
    DisplayGrowthJournal* growth = nullptr;
    struct Unmap { DisplayGrowthJournal*& p; ~Unmap() { if (p) UnmapViewOfFile(p); } } unmap{growth};
    LONG growth_index = 0;
    if (growth_mode) {
        growth = static_cast<DisplayGrowthJournal*>(MapViewOfFile(handles[5].value, FILE_MAP_READ | FILE_MAP_WRITE,
                                                                0, 0, sizeof(DisplayGrowthJournal)));
        if (!growth || !valid_display_growth_journal(*growth)) return 3;
        growth_index = InterlockedCompareExchange(&growth->count, 0, 0);
        if (growth_index >= LONG(kMaxVirtualDisplayMonitors)) return 3;
        if (GetFileType(handles[6].value) != FILE_TYPE_DISK) return 3;
    }
    DisplayDriverEffectJournal* driver = nullptr;
    struct DriverUnmap { DisplayDriverEffectJournal*& p; ~DriverUnmap() { if (p) UnmapViewOfFile(p); } } driver_unmap{driver};
    if (driver_mode) {
        driver = static_cast<DisplayDriverEffectJournal*>(MapViewOfFile(handles[5].value, FILE_MAP_READ | FILE_MAP_WRITE,
            0, 0, sizeof(DisplayDriverEffectJournal)));
        if (!driver || !valid_display_driver_effect(*driver) ||
            InterlockedCompareExchange(&driver->execution, 0, 0) != 0 ||
            InterlockedCompareExchange(&driver->outcome, 0, 0) != 0 || WaitForSingleObject(handles[6].value, 0) != WAIT_TIMEOUT) return 3;
        if (file_mode) {
            DisplayDriverEffectJournal stored;
            if (!load_display_driver_store(handles[7].value, stored, nullptr) || stored.execution || stored.outcome ||
                stored.action != driver->action || std::memcmp(&stored.before, &driver->before, sizeof(stored.before))) return 3;
        }
    }
    for (size_t i = file_mode ? 8 : driver_mode ? 7 : growth_mode ? 7 : 5; i < handles.size(); ++i)
        if (GetFileType(handles[i].value) != FILE_TYPE_DISK) return 3;
    if (!SetEvent(handles[2].value)) return 4;
    HANDLE triggers[] = {handles[0].value, handles[3].value};
    const auto result = WaitForMultipleObjects(2, triggers, FALSE, INFINITE);
    if (result != WAIT_OBJECT_0 && result != WAIT_OBJECT_0 + 1) return 4;
    // Keep all inherited package/lease handles until the complete process tree
    // is gone. A query failure is not evidence that it is safe to release them.
    while (!active_processes(handles[1].value, active) || active) Sleep(50);
    if (growth) {
        const LONG count = InterlockedCompareExchange(&growth->count, 0, 0);
        if (count == growth_index) return 0; // Caller died before publishing launch intent.
        if (count != growth_index + 1 || !valid_display_growth_journal(*growth)) return 3;
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
        while (!QueryInformationJobObject(handles[1].value, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr) ||
               info.ActiveProcesses) Sleep(50);
        // TotalProcesses survives process exit. Zero proves that CreateProcess
        // never assigned an installer; exit code or elapsed time cannot prove it.
        InterlockedExchange(&growth->steps[growth_index].execution, info.TotalProcesses ? 2 : 1);
        if (!append_display_topology_record(handles[6].value, DisplayTopologyRecordKind::Growth,
                                            growth, sizeof(*growth), nullptr)) return 5;
    }
    if (driver) {
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
        while (!QueryInformationJobObject(handles[1].value, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr) ||
               info.ActiveProcesses) Sleep(50);
        InterlockedExchange(&driver->execution, info.TotalProcesses ? 3 : 2);
        // Only this helper writes after done/death. A failed or torn write
        // leaves the pending pathname for recovery; never erase the evidence.
        if (file_mode && info.TotalProcesses && !append_display_driver_store(handles[7].value, *driver, nullptr)) return 5;
        // Even a nonzero exit may have changed the driver. Keep package locks,
        // the topology capability and pending marker until exact readback.
        while (!display_driver_effect_ready(*driver, nullptr)) Sleep(250);
        if (file_mode && (!append_display_driver_store(handles[7].value, *driver, nullptr) ||
            !commit_display_driver_store_install(handles[7].value, nullptr) ||
            !retire_display_driver_store(handles[7].value, nullptr))) return 5;
    }
    return 0;
}
} // namespace chast
