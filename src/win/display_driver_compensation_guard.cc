#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "win/display_driver_compensation_guard.h"
#include "win/display_driver_compensation_execute.h"
#include "chast/machine_state_security.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <limits>
#include <thread>
#include <system_error>
#include <mutex>

namespace chast {
namespace compensation_guard_detail {
constexpr UINT kMagic = 0x43434733; // CCG3: custody or explicitly armed single-action execution.
constexpr size_t kControls = 9, kMaxPackages = 96;
constexpr DWORD kJobDrainTimeoutMs = 5000, kJobPollIntervalMs = 50;
constexpr unsigned kJobPollAttempts = kJobDrainTimeoutMs / kJobPollIntervalMs;
enum Slot : size_t { Parent, Job, Ready, Release, Binding, Lifecycle, Compensation, Topology, Arm };
struct BindingRecord {
    UINT magic = kMagic, bytes = sizeof(BindingRecord);
    DWORD parent_pid = 0, packages = 0;
    FILETIME parent_created{};
    char operation[33]{}, decision[33]{};
    uint64_t sequence = 0;
    DisplayDriverCompensationPhase phase = DisplayDriverCompensationPhase::Authorized;
    UINT adapter_index = UINT32_MAX;
    UINT restore_adapter = UINT32_MAX;
    DisplayDriverCompensationPhase restore_desktop = DisplayDriverCompensationPhase::Authorized;
};
struct OwnedHandle {
    HANDLE value = nullptr;
    OwnedHandle() = default;
    OwnedHandle(const OwnedHandle&) = delete;
    OwnedHandle& operator=(const OwnedHandle&) = delete;
    ~OwnedHandle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct Mapped {
    void* value = nullptr;
    ~Mapped() { if (value) UnmapViewOfFile(value); }
};
bool guard_fail(std::string* error, const char* text) { if (error) *error = text; return false; }
bool guard_hex_id(const std::string& id) {
    return id.size() == 32 && std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
bool valid_binding(const BindingRecord& binding) {
    return binding.magic == kMagic && binding.bytes == sizeof(binding) && binding.parent_pid &&
        binding.packages && binding.packages <= kMaxPackages && binding.operation[32] == 0 && binding.decision[32] == 0 &&
        guard_hex_id(std::string(binding.operation, 32)) && guard_hex_id(std::string(binding.decision, 32)) && binding.sequence &&
        binding.sequence <= kMaxDisplayDriverCompensationFrames && binding.phase >= DisplayDriverCompensationPhase::Authorized &&
        binding.phase < DisplayDriverCompensationPhase::RollbackVerified &&
        ((binding.restore_desktop == DisplayDriverCompensationPhase::Authorized &&
            (binding.restore_adapter == UINT32_MAX || binding.restore_adapter < 16)) ||
         (binding.restore_adapter == UINT32_MAX && (binding.restore_desktop == DisplayDriverCompensationPhase::OutputsIntent ||
            binding.restore_desktop == DisplayDriverCompensationPhase::LayoutIntent)));
}
bool same_binding(const BindingRecord& binding, const DisplayDriverCompensationState& stored) {
    return valid_binding(binding) && stored.operation_id == binding.operation &&
        stored.authorization.decision_id == binding.decision && stored.sequence == binding.sequence &&
        stored.phase == binding.phase && stored.adapter_index == binding.adapter_index;
}
bool active_count(HANDLE job, DWORD& active) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr)) return false;
    active = info.ActiveProcesses; return true;
}
bool wait_job_empty(HANDLE job) {
    for (unsigned attempt = 0; attempt < kJobPollAttempts; ++attempt) {
        DWORD active = 0;
        if (active_count(job, active) && !active) return true;
        Sleep(kJobPollIntervalMs);
    }
    DWORD active = 0;
    return active_count(job, active) && !active;
}
bool creation_time(HANDLE process, FILETIME& created) {
    FILETIME exited{}, kernel{}, user{};
    return GetProcessTimes(process, &created, &exited, &kernel, &user) != FALSE;
}
bool expected_topology(HANDLE handle) {
    OwnedHandle expected;
    expected.value = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\chast-display-privacy-v1");
    return expected.value && CompareObjectHandles(expected.value, handle);
}
bool package_file(HANDLE handle) {
    BY_HANDLE_FILE_INFORMATION info{};
    return GetFileType(handle) == FILE_TYPE_DISK && GetFileInformationByHandle(handle, &info) &&
        !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
        ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || info.nNumberOfLinks == 1);
}
std::wstring guard_path() {
    wchar_t name[32768]{};
    DWORD size = GetModuleFileNameW(nullptr, name, static_cast<DWORD>(std::size(name)));
    return size && size < std::size(name) ? (std::filesystem::path(name).parent_path() / L"chast-display-guard.exe").wstring() : L"";
}
bool parse_inherited(const wchar_t* text, HANDLE& handle) {
    if (!text || !*text) return false;
    uintptr_t number = 0;
    for (; *text; ++text) {
        if (*text < L'0' || *text > L'9' || number > (std::numeric_limits<uintptr_t>::max() - (*text - L'0')) / 10) return false;
        number = number * 10 + (*text - L'0');
    }
    if (!number || number == std::numeric_limits<uintptr_t>::max()) return false;
    HANDLE candidate = reinterpret_cast<HANDLE>(number);
    DWORD flags = 0;
    if (!GetHandleInformation(candidate, &flags) || !(flags & HANDLE_FLAG_INHERIT)) return false;
    handle = candidate; return true;
}
struct AttributeList {
    std::vector<BYTE> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST value = nullptr;
    ~AttributeList() { if (value) DeleteProcThreadAttributeList(value); }
    bool initialize(std::vector<HANDLE>& handles) {
        SIZE_T bytes = 0; InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        storage.resize(bytes);
        auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(list, 1, 0, &bytes)) return false;
        value = list;
        return UpdateProcThreadAttribute(value, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            handles.data(), handles.size() * sizeof(HANDLE), nullptr, nullptr) != FALSE;
    }
};
} // namespace compensation_guard_detail

struct DisplayDriverCompensationGuard::Impl {
    compensation_guard_detail::OwnedHandle parent, job, ready_event, release, binding, process, drained, arm;
    std::vector<compensation_guard_detail::OwnedHandle> resources;
    DWORD thread = GetCurrentThreadId();
    bool released = false;
    bool executing = false;
    std::atomic_bool clean_release{false};
    ~Impl() { if (release.value) SetEvent(release.value); }
};
DisplayDriverCompensationGuard::DisplayDriverCompensationGuard() : impl_(std::make_shared<Impl>()) {}
DisplayDriverCompensationGuard::~DisplayDriverCompensationGuard() {
    if (impl_->release.value) SetEvent(impl_->release.value);
}
bool DisplayDriverCompensationGuard::ready() const {
    return GetCurrentThreadId() == impl_->thread && !impl_->released && impl_->process.value &&
        WaitForSingleObject(impl_->ready_event.value, 0) == WAIT_OBJECT_0 &&
        WaitForSingleObject(impl_->process.value, 0) == WAIT_TIMEOUT;
}
HANDLE DisplayDriverCompensationGuard::job() const { return !impl_->executing && ready() ? impl_->job.value : nullptr; }
DWORD DisplayDriverCompensationGuard::process_id() const { return impl_->process.value ? GetProcessId(impl_->process.value) : 0; }
DisplayCompensationGuardWait DisplayDriverCompensationGuard::release_and_wait(DWORD timeout_ms, std::string* error) {
    using namespace compensation_guard_detail;
    if (error) error->clear();
    if (GetCurrentThreadId() != impl_->thread || !impl_->process.value || !SetEvent(impl_->release.value)) {
        guard_fail(error, "cannot release compensation custody from this owner"); return DisplayCompensationGuardWait::Failed;
    }
    impl_->released = true;
    const auto wait = WaitForSingleObject(impl_->drained.value, timeout_ms);
    if (wait == WAIT_TIMEOUT) return DisplayCompensationGuardWait::Pending;
    if (wait == WAIT_OBJECT_0 && impl_->clean_release && impl_->job.value) {
        // The monitor has finished using the drained job before publishing
        // this event. Release its last parent handle on the calling thread so
        // an immediate next action cannot collide with our empty named job.
        CloseHandle(impl_->job.value); impl_->job.value = nullptr;
    }
    if (wait != WAIT_OBJECT_0 || !impl_->clean_release) {
        guard_fail(error, "compensation helper exited without confirming resource release"); return DisplayCompensationGuardWait::Failed;
    }
    return DisplayCompensationGuardWait::Released;
}
std::unique_ptr<DisplayDriverCompensationGuard> DisplayDriverCompensationGuard::start(HANDLE lifecycle, HANDLE compensation,
    HANDLE topology, const std::vector<uintptr_t>& packages, const DisplayDriverCompensationState& expected,
    std::string* error, const std::wstring& helper, uint32_t restore_adapter, DisplayDriverCompensationPhase restore_desktop) {
    using namespace compensation_guard_detail;
    if (error) error->clear();
    if (!display_driver_finalization_disk_idle(error)) return {};
    if (!process_is_elevated_administrator() || packages.empty() || packages.size() > kMaxPackages ||
        !guard_hex_id(expected.operation_id) || !guard_hex_id(expected.authorization.decision_id) || !expected_topology(topology)) {
        guard_fail(error, "invalid compensation resource handoff request"); return {};
    }
    DisplayDriverCompensationState record;
    if (!load_display_driver_compensation_store(compensation, lifecycle, record, error)) return {};
    uint32_t next = UINT32_MAX;
    auto next_desktop = DisplayDriverCompensationPhase::Authorized;
    if (restore_desktop != DisplayDriverCompensationPhase::Authorized &&
        (restore_adapter != UINT32_MAX || !next_display_driver_compensation_desktop(record, next_desktop, error) || next_desktop != restore_desktop)) {
        guard_fail(error, "compensation request does not name the next fresh desktop stage"); return {};
    }
    if (restore_adapter != UINT32_MAX &&
        (!next_display_driver_compensation_adapter(record, next, error) || next != restore_adapter)) {
        guard_fail(error, "compensation request does not name the next fresh adapter action"); return {};
    }
    auto owner = std::unique_ptr<DisplayDriverCompensationGuard>(new DisplayDriverCompensationGuard);
    auto& held = *owner->impl_;
    held.executing = restore_adapter != UINT32_MAX || restore_desktop != DisplayDriverCompensationPhase::Authorized;
    held.parent.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId());
    held.job.value = CreateJobObjectW(nullptr, display_installer_job_name);
    if (!held.job.value || GetLastError() == ERROR_ALREADY_EXISTS) {
        guard_fail(error, "another display worker job is already retained"); return {};
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!held.parent.value || !SetInformationJobObject(held.job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        guard_fail(error, "cannot establish the compensation worker job and owner identity"); return {};
    }
    held.ready_event.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    held.release.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    held.arm.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    held.drained.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    held.binding.value = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(BindingRecord), nullptr);
    Mapped mapped;
    mapped.value = held.binding.value ? MapViewOfFile(held.binding.value, FILE_MAP_WRITE, 0, 0, sizeof(BindingRecord)) : nullptr;
    if (!held.ready_event.value || !held.release.value || !held.drained.value || !held.arm.value || !mapped.value) {
        guard_fail(error, "cannot create the bounded compensation handoff controls"); return {};
    }
    auto& binding = *static_cast<BindingRecord*>(mapped.value);
    binding = {}; binding.parent_pid = GetCurrentProcessId(); binding.packages = static_cast<DWORD>(packages.size());
    std::copy(expected.operation_id.begin(), expected.operation_id.end(), binding.operation);
    std::copy(expected.authorization.decision_id.begin(), expected.authorization.decision_id.end(), binding.decision);
    binding.sequence = expected.sequence; binding.phase = expected.phase; binding.adapter_index = expected.adapter_index;
    binding.restore_adapter = restore_adapter;
    binding.restore_desktop = restore_desktop;
    if (!creation_time(held.parent.value, binding.parent_created) || !same_binding(binding, record)) {
        guard_fail(error, "compensation handoff no longer matches its recorded decision and phase"); return {};
    }
    std::vector<HANDLE> sources = {held.parent.value, held.job.value, held.ready_event.value, held.release.value,
        held.binding.value, lifecycle, compensation, topology, held.arm.value};
    const DWORD rights[kControls] = {SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
        DWORD(JOB_OBJECT_QUERY | JOB_OBJECT_TERMINATE | (held.executing ? JOB_OBJECT_ASSIGN_PROCESS : 0)),
        EVENT_MODIFY_STATE | SYNCHRONIZE, SYNCHRONIZE, FILE_MAP_READ, GENERIC_READ | READ_CONTROL,
        GENERIC_READ | READ_CONTROL | (held.executing ? GENERIC_WRITE : 0), SYNCHRONIZE, SYNCHRONIZE};
    for (auto value : packages) {
        if (!package_file(reinterpret_cast<HANDLE>(value))) { guard_fail(error, "invalid retained package handle"); return {}; }
        sources.push_back(reinterpret_cast<HANDLE>(value));
    }
    for (size_t i = 0; i < sources.size(); ++i)
        for (size_t j = 0; j < i; ++j)
            if (CompareObjectHandles(sources[i], sources[j])) { guard_fail(error, "compensation handoff aliases different resource slots"); return {}; }
    std::vector<OwnedHandle> copies(sources.size());
    std::vector<HANDLE> inherited;
    for (size_t i = 0; i < sources.size(); ++i) {
        if (!DuplicateHandle(GetCurrentProcess(), sources[i], GetCurrentProcess(), &copies[i].value,
            i < kControls ? rights[i] : 0, TRUE, i < kControls ? 0 : DUPLICATE_SAME_ACCESS)) {
            guard_fail(error, "cannot duplicate compensation custody handles"); return {};
        }
        inherited.push_back(copies[i].value);
    }
    const auto executable = helper.empty() ? guard_path() : helper;
    if (executable.empty() || executable.find(L'"') != std::wstring::npos) {
        guard_fail(error, "invalid compensation helper path"); return {};
    }
    std::wstring command = L"\"" + executable + L"\" --compensation-custody";
    for (HANDLE value : inherited) command += L" " + std::to_wstring(reinterpret_cast<uintptr_t>(value));
    AttributeList attributes;
    if (!attributes.initialize(inherited)) { guard_fail(error, "cannot restrict compensation handle inheritance"); return {}; }
    STARTUPINFOEXW startup{}; startup.StartupInfo.cb = sizeof(startup); startup.lpAttributeList = attributes.value;
    PROCESS_INFORMATION child{}; BOOL in_job = FALSE;
    if (!IsProcessInJob(GetCurrentProcess(), nullptr, &in_job) ||
        !CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | (in_job ? CREATE_BREAKAWAY_FROM_JOB : 0),
            nullptr, nullptr, &startup.StartupInfo, &child)) {
        guard_fail(error, "cannot start the independent compensation custodian"); return {};
    }
    held.process.value = child.hProcess; CloseHandle(child.hThread);
    HANDLE waits[] = {held.ready_event.value, held.process.value};
    // This helper validates inherited handles, token context and journal
    // bindings before acknowledging. Allow loaded Windows hosts enough time to
    // finish that read-only handshake; the caller still retains a bounded wait.
    const DWORD ready_wait = WaitForMultipleObjects(2, waits, FALSE, 15000);
    if (ready_wait != WAIT_OBJECT_0 || !owner->ready()) {
        DWORD helper_code = STILL_ACTIVE;
        GetExitCodeProcess(held.process.value, &helper_code);
        if (error) *error = "compensation helper did not acknowledge the bound recovery resources (wait=" +
            std::to_string(ready_wait) + ", exit=" + std::to_string(helper_code) + ")";
        return {};
    }
    // Both custodians retain the resources. The parent's monitor outlives the
    // public owner, so a lost helper cannot unlock a still-running worker.
    // Never propagate these handles into workers or their descendants.
    for (auto& copy : copies) {
        if (!SetHandleInformation(copy.value, HANDLE_FLAG_INHERIT, 0)) {
            guard_fail(error, "cannot restrict retained parent custody handles"); return {};
        }
    }
    held.resources = std::move(copies);
    try {
        std::thread([retained = owner->impl_] {
            if (WaitForSingleObject(retained->process.value, INFINITE) != WAIT_OBJECT_0) {
                static std::mutex quarantine_mutex;
                static std::vector<std::shared_ptr<Impl>> quarantine;
                { std::lock_guard lock(quarantine_mutex); quarantine.push_back(retained); }
                SetEvent(retained->drained.value);
                return;
            }
            DWORD code = 99;
            bool clean = GetExitCodeProcess(retained->process.value, &code) && code == 0;
            bool drained = false;
            for (unsigned attempt = 0; attempt < kJobPollAttempts; ++attempt) {
                DWORD active = 0;
                if (!active_count(retained->job.value, active)) {
                    clean = false;
                    TerminateJobObject(retained->job.value, 1);
                } else if (!active) {
                    drained = true;
                    break;
                } else {
                    clean = false;
                    // The helper is gone. Any process left in this private
                    // job has lost its coordinator and must not outlive the
                    // recovery leases retained by this monitor.
                    TerminateJobObject(retained->job.value, 1);
                }
                Sleep(kJobPollIntervalMs);
            }
            if (!drained) {
                // release_and_wait must return a bounded failure, while a
                // process-level quarantine keeps every lease and file lock.
                // Never claim the job drained when Windows cannot verify it.
                static std::mutex quarantine_mutex;
                static std::vector<std::shared_ptr<Impl>> quarantine;
                { std::lock_guard lock(quarantine_mutex); quarantine.push_back(retained); }
                SetEvent(retained->drained.value);
                return;
            }
            retained->resources.clear();
            retained->clean_release = clean;
            SetEvent(retained->drained.value);
        }).detach();
    } catch (const std::system_error&) {
        guard_fail(error, "cannot retain independent parent compensation supervision"); return {};
    }
    if (held.executing && (!owner->ready() || !SetEvent(held.arm.value))) {
        guard_fail(error, "cannot arm compensation after independent supervision is ready"); return {};
    }
    return owner;
}

int run_display_driver_compensation_guard(int argc, wchar_t** argv) {
    using namespace compensation_guard_detail;
    if (argc < int(2 + kControls + 1) || argc > int(2 + kControls + kMaxPackages) ||
        std::wstring(argv[1]) != L"--compensation-custody" || !process_is_elevated_administrator()) return 2;
    std::vector<OwnedHandle> handles(static_cast<size_t>(argc - 2));
    for (size_t i = 0; i < handles.size(); ++i) {
        HANDLE parsed = nullptr;
        if (!parse_inherited(argv[i + 2], parsed)) return 2;
        for (size_t j = 0; j < i; ++j) if (handles[j].value == parsed) return 2;
        handles[i].value = parsed;
        for (size_t j = 0; j < i; ++j) if (CompareObjectHandles(handles[j].value, parsed)) return 2;
        if (!SetHandleInformation(parsed, HANDLE_FLAG_INHERIT, 0)) return 2;
    }
    const auto get = [&](Slot slot) { return handles[slot].value; };
    Mapped mapped; mapped.value = MapViewOfFile(get(Binding), FILE_MAP_READ, 0, 0, sizeof(BindingRecord));
    if (!mapped.value) return 3;
    const auto binding = *static_cast<const BindingRecord*>(mapped.value);
    if (!valid_binding(binding) || binding.packages != handles.size() - kControls ||
        binding.parent_pid != GetProcessId(get(Parent)) || binding.parent_pid == GetCurrentProcessId()) return 3;
    FILETIME created{}; DWORD parent_session = 0, own_session = 0, active = 0;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    OwnedHandle expected_job;
    expected_job.value = OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, display_installer_job_name);
    if (!creation_time(get(Parent), created) || CompareFileTime(&created, &binding.parent_created) != 0 ||
        !ProcessIdToSessionId(binding.parent_pid, &parent_session) ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &own_session) || parent_session != own_session) return 3;
    if (!active_count(get(Job), active) || active) return 3;
    if (!expected_job.value || !CompareObjectHandles(expected_job.value, get(Job)) ||
        !QueryInformationJobObject(get(Job), JobObjectExtendedLimitInformation, &limits, sizeof(limits), nullptr) ||
        !(limits.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE)) return 3;
    if (!expected_topology(get(Topology))) return 3;
    if (WaitForSingleObject(get(Ready), 0) != WAIT_TIMEOUT || WaitForSingleObject(get(Release), 0) == WAIT_FAILED ||
        WaitForSingleObject(get(Arm), 0) != WAIT_TIMEOUT) return 3;
    DisplayDriverCompensationState record;
    DisplayDriverLifecycleState original;
    DisplayUninstallTopology desktop;
    DisplayUninstallDesktopContext current;
    if (!load_display_driver_compensation_store(get(Compensation), get(Lifecycle), record, nullptr) ||
        !same_binding(binding, record)) return 3;
    if (!load_display_driver_lifecycle_store(get(Lifecycle), original, nullptr)) return 3;
    if (!decode_display_uninstall_topology(original.restore_baseline.topology, desktop, nullptr) ||
        !desktop.desktop.has_boot_id) return 3;
    if (!read_display_uninstall_context(current, nullptr)) return 3;
    if (current != desktop.desktop) return 3;
    if (!display_uninstall_desktop_ready(current, nullptr)) return 3;
    for (size_t i = kControls; i < handles.size(); ++i) if (!package_file(handles[i].value)) return 3;
    uint32_t next = UINT32_MAX;
    auto next_desktop = DisplayDriverCompensationPhase::Authorized;
    if (binding.restore_desktop != DisplayDriverCompensationPhase::Authorized &&
        (!next_display_driver_compensation_desktop(record, next_desktop, nullptr) || next_desktop != binding.restore_desktop)) return 3;
    if (binding.restore_adapter != UINT32_MAX &&
        (!next_display_driver_compensation_adapter(record, next, nullptr) || next != binding.restore_adapter)) return 3;
    if (!SetEvent(get(Ready))) return 4;
    if (binding.restore_adapter != UINT32_MAX || binding.restore_desktop != DisplayDriverCompensationPhase::Authorized) {
        std::vector<uintptr_t> packages;
        for (size_t i = kControls; i < handles.size(); ++i) packages.push_back(reinterpret_cast<uintptr_t>(handles[i].value));
        return execute_display_driver_compensation_action(get(Parent), get(Job), get(Arm), get(Release),
            get(Lifecycle), get(Compensation), get(Topology), packages, record, binding.restore_adapter,
            binding.restore_adapter != UINT32_MAX ? DisplayDriverCompensationPhase::AdapterIntent : binding.restore_desktop);
    }
    // Only resource custody transfers here. Neither shared file position is
    // touched again after Ready. This custody protocol never writes journals.
    HANDLE release[] = {get(Parent), get(Release)};
    const auto result = WaitForMultipleObjects(2, release, FALSE, INFINITE);
    if (result != WAIT_OBJECT_0 && result != WAIT_OBJECT_0 + 1) return 4;
    // A persistent accounting-query failure must not pin this helper forever.
    // Give normal exits a bounded grace period; then terminate the private
    // job and require a fresh positive empty-state observation.
    if (wait_job_empty(get(Job))) return 0;
    TerminateJobObject(get(Job), 1);
    return wait_job_empty(get(Job)) ? 4 : 5;
}
} // namespace chast
