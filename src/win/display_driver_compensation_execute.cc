#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "win/display_driver_compensation_execute.h"
#include "win/display_driver_compensation_session.h"
#include "chast/machine_state_security.h"
#include <algorithm>
#include <filesystem>
#include <limits>
#include <cstring>

namespace chast {
namespace compensation_execution_detail {
constexpr UINT kMagic = 0x43415732; // CAW2: one bound adapter, output or layout request.
constexpr size_t kControls = 6, kMaxPackages = 96;
constexpr DWORD kJobDrainTimeoutMs = 5000, kJobPollIntervalMs = 50;
enum Slot : size_t { Parent, Job, Result, Lifecycle, Compensation, Topology };
struct ActionRecord {
    UINT magic = kMagic, bytes = sizeof(ActionRecord);
    DWORD parent_pid = 0;
    FILETIME parent_created{};
    char operation[33]{}, decision[33]{};
    uint64_t sequence = 0;
    UINT index = UINT32_MAX;
    DisplayDriverCompensationPhase phase = DisplayDriverCompensationPhase::AdapterIntent;
    volatile LONG done = 0;
    UINT submission = 0, system_error = 0, flags_known = 0, restart = 0;
};
struct ExecutionHandle {
    HANDLE value = nullptr;
    ExecutionHandle() = default;
    ExecutionHandle(const ExecutionHandle&) = delete;
    ExecutionHandle& operator=(const ExecutionHandle&) = delete;
    ~ExecutionHandle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
struct ExecutionMap {
    void* value = nullptr;
    ~ExecutionMap() { if (value) UnmapViewOfFile(value); }
};
bool execution_fail(std::string* error, const char* text) { if (error) *error = text; return false; }
bool same_record(const DisplayDriverCompensationState& a, const DisplayDriverCompensationState& b) {
    return a.journal_version == b.journal_version && a.operation_id == b.operation_id && a.authorization.decision_id == b.authorization.decision_id &&
        a.sequence == b.sequence && a.phase == b.phase && a.adapter_index == b.adapter_index && a.adapter_mask == b.adapter_mask;
}
bool bound_action(const ActionRecord& binding, const DisplayDriverCompensationState& record) {
    using Phase = DisplayDriverCompensationPhase;
    const bool adapter = binding.phase == Phase::AdapterIntent;
    return (record.journal_version == 3 || (adapter && record.journal_version == 2)) &&
        binding.magic == kMagic && binding.bytes == sizeof(binding) && binding.parent_pid &&
        binding.operation[32] == 0 && binding.decision[32] == 0 && record.operation_id == binding.operation &&
        record.authorization.decision_id == binding.decision && record.sequence == binding.sequence &&
        record.phase == binding.phase && record.adapter_index == binding.index &&
        (adapter ? binding.index < 16 && (record.adapter_mask & (uint32_t(1) << binding.index)) :
            (binding.phase == Phase::OutputsIntent || binding.phase == Phase::LayoutIntent) && binding.index == UINT32_MAX);
}
bool creation(HANDLE process, FILETIME& created) {
    FILETIME exited{}, kernel{}, user{};
    return GetProcessTimes(process, &created, &exited, &kernel, &user) != FALSE;
}
bool wait_job_empty(HANDLE job, DWORD timeout_ms) {
    const ULONGLONG until = GetTickCount64() + timeout_ms;
    do {
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
        if (QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr) &&
            !info.ActiveProcesses) return true;
        if (GetTickCount64() >= until) break;
        Sleep(kJobPollIntervalMs);
    } while (true);
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
    return QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr) &&
        !info.ActiveProcesses;
}
bool disk_handle(HANDLE handle) {
    BY_HANDLE_FILE_INFORMATION info{};
    return GetFileType(handle) == FILE_TYPE_DISK && GetFileInformationByHandle(handle, &info) &&
        !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
        ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || info.nNumberOfLinks == 1);
}
bool package_verified(const DisplayDriverLifecycleState& original, VirtualDisplayPackageGuard& guard, std::string& digest) {
    return verify_virtual_display_package(default_virtual_display_package_dir(), nullptr, nullptr, &digest, &guard) ==
        VirtualDisplayPackageStatus::Ok && guard.active() && !guard.native_handles().empty() && digest == original.restore_baseline.package_sha256;
}
std::wstring worker_path() {
    wchar_t path[32768]{};
    const auto size = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    return size && size < std::size(path) ? (std::filesystem::path(path).parent_path() / L"chast-display-guard.exe").wstring() : L"";
}
bool inherited_handle(const wchar_t* text, HANDLE& handle) {
    if (!text || !*text) return false;
    uintptr_t value = 0;
    for (; *text; ++text) {
        if (*text < L'0' || *text > L'9' || value > (std::numeric_limits<uintptr_t>::max() - (*text - L'0')) / 10) return false;
        value = value * 10 + (*text - L'0');
    }
    if (!value || value == std::numeric_limits<uintptr_t>::max()) return false;
    HANDLE candidate = reinterpret_cast<HANDLE>(value); DWORD flags = 0;
    if (!GetHandleInformation(candidate, &flags) || !(flags & HANDLE_FLAG_INHERIT)) return false;
    handle = candidate; return true;
}
struct ExecutionAttributes {
    std::vector<BYTE> storage;
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
    ~ExecutionAttributes() { if (list) DeleteProcThreadAttributeList(list); }
    bool initialize(std::vector<HANDLE>& inherited, HANDLE& job) {
        SIZE_T bytes = 0; InitializeProcThreadAttributeList(nullptr, 2, 0, &bytes); storage.resize(bytes);
        auto* prepared = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(prepared, 2, 0, &bytes)) return false;
        list = prepared;
        return UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(), inherited.size() * sizeof(HANDLE), nullptr, nullptr) &&
            UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof(job), nullptr, nullptr);
    }
};
DisplayAdapterExecutionResult execution_result(bool exit_known, DWORD exit_code, const ActionRecord& result,
    const ActionRecord& expected, const DisplayDriverCompensationState& intent) {
    DisplayAdapterExecutionResult observed;
    observed.recorded = true; observed.worker_exit_known = exit_known;
    observed.worker_exit_code = exit_known ? exit_code : 0;
    if (!exit_known || exit_code || result.done != 1 || !bound_action(result, intent) ||
        result.parent_pid != expected.parent_pid || CompareFileTime(&result.parent_created, &expected.parent_created) != 0 ||
        result.flags_known > 1 || result.restart > 1) return observed;
    auto candidate = observed;
    candidate.receipt_valid = true;
    candidate.request = {static_cast<DisplayAdapterRestoreSubmission>(result.submission), result.system_error,
        result.flags_known != 0, result.restart != 0};
    return display_adapter_execution_result_valid(candidate) ? candidate : observed;
}
DisplayDesktopExecutionResult desktop_execution_result(bool exit_known, DWORD exit_code, const ActionRecord& result,
    const ActionRecord& expected, const DisplayDriverCompensationState& intent) {
    DisplayDesktopExecutionResult observed;
    observed.recorded = true; observed.worker_exit_known = exit_known; observed.worker_exit_code = exit_known ? exit_code : 0;
    if (!exit_known || exit_code || result.done != 1 || !bound_action(result, intent) ||
        result.phase != expected.phase || result.parent_pid != expected.parent_pid ||
        CompareFileTime(&result.parent_created, &expected.parent_created) || result.flags_known || result.restart) return observed;
    auto candidate = observed;
    candidate.receipt_valid = true;
    candidate.request = {static_cast<DisplayLayoutRestoreSubmission>(result.submission), result.system_error};
    if (!display_desktop_execution_result_valid(candidate) ||
        (intent.phase == DisplayDriverCompensationPhase::OutputsIntent &&
         candidate.request.submission != DisplayLayoutRestoreSubmission::NotSubmitted &&
         candidate.request.submission != DisplayLayoutRestoreSubmission::AlreadyRestored)) return observed;
    return candidate;
}
} // namespace compensation_execution_detail

bool next_display_driver_compensation_adapter(const DisplayDriverCompensationState& record, uint32_t& index, std::string* error) {
    using namespace compensation_execution_detail;
    using Phase = DisplayDriverCompensationPhase;
    index = UINT32_MAX;
    if (record.journal_version != 2 && record.journal_version != 3)
        return execution_fail(error, "legacy compensation lacks durable request evidence and cannot launch further actions");
    if (record.phase == Phase::AdapterDrained && record.execution.recorded && record.execution.receipt_valid &&
        record.execution.request.submission == DisplayAdapterRestoreSubmission::WorkerNeverStarted &&
        display_adapter_execution_result_valid(record.execution) && record.adapter_mask && !(record.adapter_mask & 0xffff0000u)) {
        index = record.adapter_index;
        return true;
    }
    if ((record.phase != Phase::Authorized && record.phase != Phase::AdapterConfirmed) ||
        (record.phase == Phase::AdapterConfirmed && record.adapter_index >= 16) || !record.adapter_mask || (record.adapter_mask & 0xffff0000u))
        return execution_fail(error, "only an authorized or confirmed compensation can begin its next adapter; unresolved actions never replay");
    for (uint32_t i = record.phase == Phase::Authorized ? 0 : record.adapter_index + 1; i < 16; ++i) {
        if (record.adapter_mask & (uint32_t(1) << i)) { index = i; return true; }
    }
    return execution_fail(error, "all planned adapters are already confirmed; output and layout recovery must be handled separately");
}
bool next_display_driver_compensation_desktop(const DisplayDriverCompensationState& record,
    DisplayDriverCompensationPhase& intent, std::string* error) {
    using Phase = DisplayDriverCompensationPhase;
    intent = Phase::Authorized;
    if (record.journal_version != 3)
        return compensation_execution_detail::execution_fail(error, "desktop execution requires CDC3 request evidence; do not upgrade historical actions");
    if (record.phase == Phase::OutputsDrained && record.desktop_execution.recorded &&
        record.desktop_execution.receipt_valid &&
        (record.desktop_execution.request.submission == DisplayLayoutRestoreSubmission::NotSubmitted ||
         record.desktop_execution.request.submission == DisplayLayoutRestoreSubmission::WorkerNeverStarted) &&
        !record.desktop_execution.request.system_error) {
        // OutputsIntent performs an observation only. A clean NotSubmitted
        // receipt proves that retrying this probe cannot replay a device write.
        intent = Phase::OutputsIntent; return true;
    }
    if (record.phase == Phase::LayoutDrained && record.desktop_execution.recorded &&
        record.desktop_execution.receipt_valid && record.desktop_execution.request.submission ==
            DisplayLayoutRestoreSubmission::WorkerNeverStarted && !record.desktop_execution.request.system_error &&
        display_desktop_execution_result_valid(record.desktop_execution)) {
        intent = Phase::LayoutIntent; return true;
    }
    if (record.phase == Phase::OutputsConfirmed) { intent = Phase::LayoutIntent; return true; }
    const bool no_adapters = record.phase == Phase::Authorized && record.adapter_mask == 0;
    const bool last_adapter = record.phase == Phase::AdapterConfirmed && record.adapter_index < 16 &&
        (record.adapter_mask & (uint32_t(1) << record.adapter_index)) && !(record.adapter_mask >> (record.adapter_index + 1));
    if (no_adapters || last_adapter) { intent = Phase::OutputsIntent; return true; }
    return compensation_execution_detail::execution_fail(error, "output/layout action requires completed adapters or confirmed outputs; unresolved actions cannot replay");
}

int execute_display_driver_compensation_action(HANDLE parent, HANDLE job, HANDLE arm, HANDLE release,
    HANDLE lifecycle, HANDLE compensation, HANDLE topology, const std::vector<uintptr_t>& packages,
    const DisplayDriverCompensationState& expected, uint32_t index, DisplayDriverCompensationPhase action_phase) {
    using namespace compensation_execution_detail;
    using Phase = DisplayDriverCompensationPhase;
    HANDLE waits[] = {arm, parent, release};
    const auto armed = WaitForMultipleObjects(3, waits, FALSE, INFINITE);
    if (armed == WAIT_OBJECT_0 + 1 || armed == WAIT_OBJECT_0 + 2) return 0; // No launch permission ever arrived.
    if (armed != WAIT_OBJECT_0 || !wait_job_empty(job, kJobDrainTimeoutMs) ||
        packages.empty() || packages.size() > kMaxPackages) return 5;
    DisplayDriverCompensationState record;
    DisplayDriverLifecycleState original;
    uint32_t next = UINT32_MAX;
    Phase next_desktop = Phase::Authorized;
    const bool adapter = action_phase == Phase::AdapterIntent;
    if (!load_display_driver_compensation_store(compensation, lifecycle, record, nullptr) || !same_record(expected, record) ||
        (adapter ? !next_display_driver_compensation_adapter(record, next, nullptr) || next != index :
            index != UINT32_MAX || !next_display_driver_compensation_desktop(record, next_desktop, nullptr) || next_desktop != action_phase) ||
        !load_display_driver_lifecycle_store(lifecycle, original, nullptr)) return 5;
    VirtualDisplayPackageGuard package;
    std::string digest;
    if (!package_verified(original, package, digest)) return 5;
    // Prepare every resource that can fail before publishing the durable
    // intent. The worker is created suspended first; after the intent flush,
    // ResumeThread is the final launch step and has an explicit no-start receipt.
    ExecutionHandle self, section;
    self.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId());
    section.value = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(ActionRecord), nullptr);
    ExecutionMap mapped;
    mapped.value = section.value ? MapViewOfFile(section.value, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(ActionRecord)) : nullptr;
    if (!self.value || !mapped.value) return 6;
    auto& action = *static_cast<ActionRecord*>(mapped.value);
    action = {}; action.parent_pid = GetCurrentProcessId(); action.sequence = expected.sequence + 1; action.index = index;
    action.phase = action_phase;
    std::copy(expected.operation_id.begin(), expected.operation_id.end(), action.operation);
    std::copy(expected.authorization.decision_id.begin(), expected.authorization.decision_id.end(), action.decision);
    if (!creation(self.value, action.parent_created)) return 6;
    std::vector<HANDLE> sources{self.value, job, section.value, lifecycle, compensation, topology};
    for (auto value : packages) {
        if (!disk_handle(reinterpret_cast<HANDLE>(value))) return 6;
        sources.push_back(reinterpret_cast<HANDLE>(value));
    }
    const DWORD rights[kControls] = {SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, JOB_OBJECT_QUERY,
        FILE_MAP_READ | FILE_MAP_WRITE, GENERIC_READ | READ_CONTROL, GENERIC_READ | READ_CONTROL, SYNCHRONIZE};
    std::vector<ExecutionHandle> copies(sources.size());
    std::vector<HANDLE> inherited;
    for (size_t i = 0; i < sources.size(); ++i) {
        if (!DuplicateHandle(GetCurrentProcess(), sources[i], GetCurrentProcess(), &copies[i].value,
            i < kControls ? rights[i] : 0, TRUE, i < kControls ? 0 : DUPLICATE_SAME_ACCESS)) return 6;
        inherited.push_back(copies[i].value);
    }
    ExecutionAttributes attributes;
    if (!attributes.initialize(inherited, job)) return 6;
    const auto executable = worker_path();
    if (executable.empty() || executable.find(L'"') != std::wstring::npos) return 6;
    std::wstring command = L"\"" + executable + (adapter ? L"\" --compensation-adapter-worker" : L"\" --compensation-desktop-worker");
    for (HANDLE value : inherited) command += L" " + std::to_wstring(reinterpret_cast<uintptr_t>(value));
    STARTUPINFOEXW startup{}; startup.StartupInfo.cb = sizeof(startup); startup.lpAttributeList = attributes.list;

    // Create the worker while it is suspended, before writing the durable
    // intent. A CreateProcessW failure therefore leaves the authorization
    // retryable and cannot strand an action that never had a worker.
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &process)) return 6;
    ExecutionHandle worker; worker.value = process.hProcess;
    ExecutionHandle worker_thread; worker_thread.value = process.hThread;
    copies.clear();
    const auto terminate_suspended_worker = [&](DWORD requested_exit, DWORD* actual_exit = nullptr) {
        if (!worker.value) return false;
        DWORD wait = WaitForSingleObject(worker.value, 0);
        if (wait == WAIT_TIMEOUT) {
            if (!TerminateProcess(worker.value, requested_exit)) return false;
            wait = WaitForSingleObject(worker.value, 5000);
        }
        DWORD code = 0;
        if (wait != WAIT_OBJECT_0 || !GetExitCodeProcess(worker.value, &code)) return false;
        if (actual_exit) *actual_exit = code;
        return true;
    };

    DisplayDriverCompensationObservation observed;
    DisplayDriverCompensationAssessment assessment;
    if (!collect_display_driver_compensation_observation(original, &record, digest, observed, assessment, nullptr)) {
        terminate_suspended_worker(5);
        return 5;
    }
    if (WaitForSingleObject(parent, 0) != WAIT_TIMEOUT) {
        terminate_suspended_worker(5);
        return 0; // The original coordinator disappeared before any intent or worker action.
    }
    if (!append_display_driver_compensation_store(compensation, lifecycle, action_phase, index, observed, nullptr)) {
        terminate_suspended_worker(5);
        return 5;
    }
    // The append routine validates and flushes this exact transition before
    // returning. Build its in-memory view from that validated input so no
    // fallible disk read can strand an intent before the worker is resumed.
    record.phase = action_phase;
    record.adapter_index = index;
    record.sequence = expected.sequence + 1;
    record.observation = observed;
    record.execution = {};
    record.desktop_execution = {};
    const auto binding = action;

    // The journal now contains the exact intent the suspended worker will
    // validate. No worker code can run before this point.
    const bool worker_started = ResumeThread(worker_thread.value) != static_cast<DWORD>(-1);
    DWORD terminated_code = 0;
    if (!worker_started && !terminate_suspended_worker(kDisplayCompensationWorkerNeverStartedExitCode, &terminated_code))
        return 6; // Keep the durable intent unresolved unless termination is proven.
    if (worker_started && CloseHandle(worker_thread.value)) worker_thread.value = nullptr;
    if (WaitForSingleObject(worker.value, INFINITE) != WAIT_OBJECT_0) return 6;
    if (!wait_job_empty(job, kJobDrainTimeoutMs)) {
        // A finished worker must not leave an unbounded descendant tree. The
        // parent custodian independently verifies this termination and keeps
        // all leases if Windows cannot confirm an empty job.
        if (!TerminateJobObject(job, 6) || !wait_job_empty(job, kJobDrainTimeoutMs)) return 7;
        return 7; // The action receipt remains unresolved after forced drain.
    }
    DWORD exit_code = 99;
    const bool exit_known = worker_started && GetExitCodeProcess(worker.value, &exit_code) != FALSE;
    InterlockedCompareExchange(&action.done, 0, 0);
    DisplayAdapterExecutionResult no_start_adapter;
    DisplayDesktopExecutionResult no_start_desktop;
    if (!worker_started) {
        no_start_adapter = {true, true, terminated_code, true,
            {DisplayAdapterRestoreSubmission::WorkerNeverStarted, ERROR_SUCCESS, false, false}};
        no_start_desktop = {true, true, terminated_code, true,
            {DisplayLayoutRestoreSubmission::WorkerNeverStarted, ERROR_SUCCESS}};
    }
    const auto outcome = worker_started ? execution_result(exit_known, exit_code, action, binding, record) : no_start_adapter;
    const auto desktop_outcome = worker_started ? desktop_execution_result(exit_known, exit_code, action, binding, record) : no_start_desktop;
    const auto drained_phase = adapter ? Phase::AdapterDrained : action_phase == Phase::OutputsIntent ? Phase::OutputsDrained : Phase::LayoutDrained;
    const auto confirmed_phase = adapter ? Phase::AdapterConfirmed : action_phase == Phase::OutputsIntent ? Phase::OutputsConfirmed : Phase::LayoutConfirmed;

    // Worker file-position use has finished. Publish drain only with a fresh,
    // complete observation; a bad observation preserves the unresolved intent.
    const auto until = GetTickCount64() + 5000;
    bool collected = false;
    do {
        collected = collect_display_driver_compensation_observation(original, &record, digest, observed, assessment, nullptr);
        if (collected) break;
        Sleep(100);
    } while (GetTickCount64() < until);
    if (!collected || !append_display_driver_compensation_store(compensation, lifecycle, drained_phase, index, observed, nullptr,
            adapter ? &outcome : nullptr, adapter ? nullptr : &desktop_outcome) ||
        !load_display_driver_compensation_store(compensation, lifecycle, record, nullptr) ||
        record.phase != drained_phase || record.adapter_index != index || record.sequence != expected.sequence + 2) return 7;
    const bool retryable_output_probe = !adapter && action_phase == Phase::OutputsIntent &&
        record.desktop_execution.recorded && record.desktop_execution.receipt_valid &&
        record.desktop_execution.request.submission == DisplayLayoutRestoreSubmission::NotSubmitted &&
        !record.desktop_execution.request.system_error;
    const bool worker_never_started = (adapter && record.execution.recorded && record.execution.receipt_valid &&
        record.execution.request.submission == DisplayAdapterRestoreSubmission::WorkerNeverStarted) ||
        (!adapter && record.desktop_execution.recorded && record.desktop_execution.receipt_valid &&
         record.desktop_execution.request.submission == DisplayLayoutRestoreSubmission::WorkerNeverStarted);
    if (adapter ? (!worker_never_started && !display_adapter_execution_allows_confirmation(record.execution, nullptr)) :
        (!retryable_output_probe && !worker_never_started && !display_desktop_execution_allows_confirmation(
            record.desktop_execution, action_phase == Phase::LayoutIntent, nullptr))) return 7;
    if (retryable_output_probe || worker_never_started) return 0;
    const auto effect_until = GetTickCount64() + 5000;
    do {
        const auto read = [&](DisplayDriverCompensationObservation& current, std::string* error) {
            DisplayDriverCompensationAssessment checked;
            return collect_display_driver_compensation_observation(original, &record, digest, current, checked, error);
        };
        const bool confirmed = adapter ? observe_display_driver_adapter_restored(original, record, read, observed, nullptr) :
            action_phase == Phase::OutputsIntent ? observe_display_driver_outputs_restored(original, record, read, observed, nullptr) :
                observe_display_driver_layout_restored(original, record, read, observed, nullptr);
        if (confirmed)
            return append_display_driver_compensation_store(compensation, lifecycle, confirmed_phase, index, observed, nullptr) ? 0 : 8;
        Sleep(100);
    } while (GetTickCount64() < effect_until);
    return 8;
}

int run_display_driver_compensation_worker(int argc, wchar_t** argv) {
    using namespace compensation_execution_detail;
    if (argc < int(2 + kControls + 1) || argc > int(2 + kControls + kMaxPackages) ||
        (std::wstring(argv[1]) != L"--compensation-adapter-worker" && std::wstring(argv[1]) != L"--compensation-desktop-worker") ||
        !process_is_elevated_administrator()) return 2;
    const bool adapter = std::wstring(argv[1]) == L"--compensation-adapter-worker";
    std::vector<ExecutionHandle> handles(static_cast<size_t>(argc - 2));
    for (size_t i = 0; i < handles.size(); ++i) {
        HANDLE value = nullptr;
        if (!inherited_handle(argv[i + 2], value)) return 2;
        for (size_t j = 0; j < i; ++j)
            if (handles[j].value == value || CompareObjectHandles(handles[j].value, value)) return 2;
        handles[i].value = value;
        if (!SetHandleInformation(value, HANDLE_FLAG_INHERIT, 0)) return 2;
    }
    const auto get = [&](Slot slot) { return handles[slot].value; };
    ExecutionMap mapped; mapped.value = MapViewOfFile(get(Result), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(ActionRecord));
    if (!mapped.value) return 3;
    auto& action = *static_cast<ActionRecord*>(mapped.value);
    const auto binding = action;
    FILETIME created{}; DWORD parent_session = 0, own_session = 0; BOOL in_job = FALSE;
    ExecutionHandle expected_job, expected_topology;
    expected_job.value = OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, display_installer_job_name);
    expected_topology.value = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\chast-display-privacy-v1");
    if (adapter != (binding.phase == DisplayDriverCompensationPhase::AdapterIntent) ||
        !binding.parent_pid || binding.parent_pid != GetProcessId(get(Parent)) || binding.parent_pid == GetCurrentProcessId() || binding.done ||
        !creation(get(Parent), created) || CompareFileTime(&created, &binding.parent_created) != 0 ||
        WaitForSingleObject(get(Parent), 0) != WAIT_TIMEOUT || !ProcessIdToSessionId(binding.parent_pid, &parent_session) ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &own_session) || parent_session != own_session ||
        !expected_job.value || !CompareObjectHandles(get(Job), expected_job.value) ||
        !IsProcessInJob(GetCurrentProcess(), get(Job), &in_job) || !in_job ||
        !expected_topology.value || !CompareObjectHandles(get(Topology), expected_topology.value)) return 3;
    // Workers must not keep the job alive if both supervisors die. Drop both
    // query handles before any potentially blocking installer call.
    CloseHandle(handles[Job].value); handles[Job].value = nullptr;
    CloseHandle(expected_job.value); expected_job.value = nullptr;
    for (size_t i = kControls; i < handles.size(); ++i) if (!disk_handle(handles[i].value)) return 3;
    DisplayDriverLifecycleState original;
    DisplayDriverCompensationState intent;
    if (!load_display_driver_lifecycle_store(get(Lifecycle), original, nullptr) ||
        !load_display_driver_compensation_store(get(Compensation), get(Lifecycle), intent, nullptr) || !bound_action(binding, intent)) return 3;
    VirtualDisplayPackageGuard package;
    std::string digest;
    if (!package_verified(original, package, digest)) return 3;
    const auto revalidate = [&](DisplayDriverCompensationObservation& observed, std::string* error) {
        DisplayDriverCompensationAssessment assessment;
        return WaitForSingleObject(get(Parent), 0) == WAIT_TIMEOUT &&
            collect_display_driver_compensation_observation(original, &intent, digest, observed, assessment, error);
    };
    if (adapter) {
        const auto outcome = submit_display_driver_adapter_restore(original, intent, revalidate, nullptr);
        action.submission = static_cast<UINT>(outcome.submission); action.system_error = outcome.system_error;
        action.flags_known = outcome.install_flags_known ? 1 : 0; action.restart = outcome.restart_required ? 1 : 0;
    } else {
        DisplayLayoutRestoreResult outcome;
        if (intent.phase == DisplayDriverCompensationPhase::LayoutIntent)
            outcome = submit_display_driver_layout_restore(original, intent, revalidate, nullptr);
        else outcome = inspect_display_driver_outputs_restore(original, intent, revalidate, nullptr);
        action.submission = static_cast<UINT>(outcome.submission); action.system_error = outcome.system_error;
        action.flags_known = action.restart = 0;
    }
    InterlockedExchange(&action.done, 1);
    return 0;
}
} // namespace chast
