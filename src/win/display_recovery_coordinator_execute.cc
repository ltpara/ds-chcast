#define NOMINMAX
#include "win/display_recovery_coordinator_execute.h"
#include "win/display_uninstall_topology.h"
#include "chast/machine_state_security.h"
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <limits>
#include <type_traits>

namespace chast {
namespace {
constexpr uint32_t kIntentMagic = 0x31574943; // CIW1
constexpr uint32_t kReceiptMagic = 0x31525743; // CWR1
constexpr uint32_t kWorkerMagic = 0x31574c43; // CLW1
constexpr uint32_t kModeWorkerMagic = 0x314d5743; // CWM1
constexpr uint32_t kProtocolVersion = 1;
constexpr DWORD kWorkerTimeoutMs = 120000;
constexpr DWORD kWorkerDrainMs = 5000;
constexpr size_t kMaxLayoutBytes = kDisplayRecoveryCoordinatorMaxDecisionBytes;

bool fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}

bool sha256(const uint8_t* data, size_t size, std::array<uint8_t, 32>& output) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD object_bytes = 0, received = 0;
    std::vector<uint8_t> object;
    bool ok = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
        BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&object_bytes),
            sizeof(object_bytes), &received, 0) >= 0 && received == sizeof(object_bytes) && object_bytes;
    if (ok) {
        object.resize(object_bytes);
        ok = BCryptCreateHash(algorithm, &hash, object.data(), object_bytes, nullptr, 0, 0) >= 0 &&
            size <= ULONG_MAX && (size == 0 || (data &&
                BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0) >= 0)) &&
            BCryptFinishHash(hash, output.data(), static_cast<ULONG>(output.size()), 0) >= 0;
    }
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    return ok;
}

bool is_mode_write(DisplayRecoveryCoordinatorActionKind kind) {
    return kind == DisplayRecoveryCoordinatorActionKind::RestoreRuntimeMode ||
        kind == DisplayRecoveryCoordinatorActionKind::RestoreSavedMode;
}

uint32_t mode_action_plane(DisplayRecoveryCoordinatorActionKind kind) {
    return kind == DisplayRecoveryCoordinatorActionKind::RestoreRuntimeMode ||
        kind == DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode ? 0u : 1u;
}

void put_u32(std::vector<uint8_t>& bytes, uint32_t value) {
    for (unsigned i = 0; i != 4; ++i) bytes.push_back(static_cast<uint8_t>(value >> (i * 8)));
}

uint32_t get_u32(const uint8_t* bytes) {
    return uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) |
        (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
}

std::vector<uint8_t> make_intent(uint32_t action_id,
    const std::array<uint8_t, 32>& precondition) {
    std::vector<uint8_t> bytes{'C', 'I', 'W', '1'};
    put_u32(bytes, kProtocolVersion);
    put_u32(bytes, action_id);
    bytes.insert(bytes.end(), precondition.begin(), precondition.end());
    return bytes;
}

bool read_intent(const DisplayRecoveryCoordinatorRecord& record, uint32_t action_id,
    std::array<uint8_t, 32>& precondition) {
    const auto& bytes = record.payload;
    if (record.kind != DisplayRecoveryCoordinatorRecordKind::ActionIntent ||
        bytes.size() != 44 || std::memcmp(bytes.data(), "CIW1", 4) != 0 ||
        get_u32(bytes.data() + 4) != kProtocolVersion || get_u32(bytes.data() + 8) != action_id)
        return false;
    std::copy(bytes.begin() + 12, bytes.end(), precondition.begin());
    return true;
}

std::vector<uint8_t> make_evidence(DisplayRecoveryCoordinatorActionKind kind,
    const std::vector<uint8_t>& observed) {
    std::array<uint8_t, 32> hash{};
    if (!sha256(observed.data(), observed.size(), hash)) return {};
    std::vector<uint8_t> bytes{'C', 'R', 'V', '1'};
    put_u32(bytes, static_cast<uint32_t>(kind));
    bytes.insert(bytes.end(), hash.begin(), hash.end());
    return bytes;
}

std::vector<uint8_t> make_worker_receipt(uint32_t action_id,
    const DisplayRecoveryCoordinatorWorkerReceipt& receipt) {
    std::vector<uint8_t> bytes{'C', 'W', 'R', '1'};
    put_u32(bytes, kProtocolVersion);
    put_u32(bytes, action_id);
    put_u32(bytes, receipt.process_id);
    put_u32(bytes, receipt.process_created.dwLowDateTime);
    put_u32(bytes, receipt.process_created.dwHighDateTime);
    put_u32(bytes, receipt.exit_code);
    put_u32(bytes, static_cast<uint32_t>(receipt.result));
    put_u32(bytes, receipt.system_error);
    bytes.insert(bytes.end(), receipt.precondition_sha256.begin(), receipt.precondition_sha256.end());
    return bytes;
}

bool read_worker_receipt(const DisplayRecoveryCoordinatorRecord& record, uint32_t action_id,
    const std::array<uint8_t, 32>& precondition) {
    const auto& bytes = record.payload;
    constexpr size_t expected = 68;
    if (record.kind != DisplayRecoveryCoordinatorRecordKind::WorkerReceipt || bytes.size() != expected ||
        std::memcmp(bytes.data(), "CWR1", 4) != 0 || get_u32(bytes.data() + 4) != kProtocolVersion ||
        get_u32(bytes.data() + 8) != action_id || get_u32(bytes.data() + 12) == 0 ||
        get_u32(bytes.data() + 24) != 0 || get_u32(bytes.data() + 32) != ERROR_SUCCESS ||
        (get_u32(bytes.data() + 28) != static_cast<uint32_t>(DisplayRecoveryCoordinatorWorkerResult::Submitted) &&
         get_u32(bytes.data() + 28) != static_cast<uint32_t>(DisplayRecoveryCoordinatorWorkerResult::AlreadyTarget)) ||
        !std::equal(precondition.begin(), precondition.end(), bytes.begin() + 36)) return false;
    const uint64_t created = uint64_t(get_u32(bytes.data() + 16)) |
        (uint64_t(get_u32(bytes.data() + 20)) << 32);
    return created != 0;
}

bool is_layout_kind(DisplayRecoveryCoordinatorActionKind kind) {
    return kind == DisplayRecoveryCoordinatorActionKind::RestoreLayout ||
        kind == DisplayRecoveryCoordinatorActionKind::VerifyLayout;
}

bool is_supported_action(DisplayRecoveryCoordinatorActionKind kind) {
    return is_layout_kind(kind) ||
        kind == DisplayRecoveryCoordinatorActionKind::RestoreRuntimeMode ||
        kind == DisplayRecoveryCoordinatorActionKind::RestoreSavedMode ||
        kind == DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode ||
        kind == DisplayRecoveryCoordinatorActionKind::VerifySavedMode;
}

bool same_luid(LUID left, LUID right) {
    return left.LowPart == right.LowPart && left.HighPart == right.HighPart;
}

bool same_binding(const DisplayDriverRecoveryBinding& left,
    const DisplayDriverRecoveryBinding& right) {
    return left.operation_id == right.operation_id &&
        left.authorization.decision_id == right.authorization.decision_id &&
        left.authorization.actor_sid == right.authorization.actor_sid &&
        left.authorization.acknowledged_at == right.authorization.acknowledged_at &&
        left.compensation_sequence == right.compensation_sequence && left.recovery == right.recovery;
}

std::vector<uint8_t> encode_mode_value(const PersistentModeSemanticValue& value) {
    std::vector<uint8_t> bytes;
    bytes.reserve(40);
    put_u32(bytes, value.fields);
    put_u32(bytes, value.width);
    put_u32(bytes, value.height);
    put_u32(bytes, value.refresh_hz);
    put_u32(bytes, value.bits_per_pixel);
    put_u32(bytes, static_cast<uint32_t>(value.position_x));
    put_u32(bytes, static_cast<uint32_t>(value.position_y));
    put_u32(bytes, value.orientation);
    put_u32(bytes, value.display_flags);
    put_u32(bytes, value.fixed_output);
    return bytes;
}

using TopologyReady = std::function<bool(const DisplayUninstallDesktopContext&, std::string*)>;

bool validate_mode_desktop_context(const DisplayRecoveryCoordinatorPlan& plan,
    const DisplayRecoveryCoordinatorExecutionHooks& hooks, std::string* error) {
    DisplayUninstallTopology approved_layout;
    if (!decode_display_uninstall_topology(plan.target_layout, approved_layout, error) ||
        !approved_layout.desktop.has_boot_id || !approved_layout.desktop.session_id ||
        approved_layout.desktop.owner_sid.empty())
        return fail(error, "mode action has no complete boot-bound desktop identity");
    const auto read_context = hooks.current_desktop_context ? hooks.current_desktop_context :
        std::function<bool(DisplayUninstallDesktopContext&, std::string*)>(
            [](DisplayUninstallDesktopContext& context, std::string* detail) {
                return read_display_uninstall_context(context, detail);
            });
    const auto ready = hooks.desktop_ready ? hooks.desktop_ready :
        TopologyReady(display_uninstall_desktop_ready);
    DisplayUninstallDesktopContext first, second;
    if (!read_context(first, error) || !read_context(second, error) || first != second ||
        first != approved_layout.desktop || !ready(first, error) || !ready(second, error))
        return fail(error, "mode action is not bound to the original active, unlocked desktop context");
    return true;
}

bool observe_mode_state(DisplayDriverRecoveryReservation& reservation,
    const DisplayRecoveryCoordinatorPlan& plan, const DisplayRecoveryCoordinatorAction& action,
    uint32_t expected_plane, const DisplayRecoveryCoordinatorExecutionHooks& hooks,
    std::shared_ptr<PersistentDisplayModeBackend> backend,
    DisplayDriverRecoveryPersistentModeObservation& observed, std::string* error) {
    observed = {};
    if (action.source_index >= plan.sources.size() || action.mode_target_index >= plan.mode_targets.size())
        return fail(error, "mode action has no exact approved source and target");
    const auto& source = plan.sources[action.source_index];
    const auto& target = plan.mode_targets[action.mode_target_index];
    if (source.binding.recovery.identity.kind != DisplayRecoveryKind::PersistentMode ||
        target.output_index != source.output_index || target.plane != expected_plane)
        return fail(error, "mode action does not match its CCO1 source or plane");
    if (!validate_mode_desktop_context(plan, hooks, error) ||
        !reservation.observe_selected_persistent_mode(observed, error, std::move(backend)) ||
        !same_binding(observed.binding, source.binding) ||
        observed.output_mapping.classification != DisplayRecoveryOutputMappingClass::UniqueBaselineMatch ||
        observed.output_mapping.monitor_instance.empty() ||
        _wcsicmp(observed.output_mapping.monitor_instance.c_str(), source.monitor_instance.c_str()) != 0 ||
        !same_luid(observed.output_mapping.target_adapter, source.target_adapter) ||
        observed.output_mapping.target_id != source.target_id ||
        _wcsicmp(observed.semantics.monitor.c_str(), source.monitor_interface.c_str()) != 0)
        return fail(error, "mode action could not revalidate the exact reserved CPM1 identity");
    return validate_mode_desktop_context(plan, hooks, error);
}

bool observe_mode(DisplayDriverRecoveryReservation& reservation,
    const DisplayRecoveryCoordinatorPlan& plan, const DisplayRecoveryCoordinatorAction& action,
    const DisplayRecoveryCoordinatorExecutionHooks& hooks,
    std::shared_ptr<PersistentDisplayModeBackend> backend,
    std::vector<uint8_t>& evidence, std::string* error) {
    evidence.clear();
    const uint32_t plane = mode_action_plane(action.kind);
    DisplayDriverRecoveryPersistentModeObservation observed;
    if (!observe_mode_state(reservation, plan, action, plane, hooks,
            std::move(backend), observed, error)) return false;
    const auto& target = plan.mode_targets[action.mode_target_index];
    const auto& value = observed.observed.planes[plane];
    if (value != target.value)
        return fail(error, plane == 0
            ? "runtime display mode does not match the approved target"
            : "saved registry display mode does not match the approved target");
    evidence = make_evidence(action.kind, encode_mode_value(value));
    return !evidence.empty() || fail(error, "cannot hash the observed display mode plane");
}

bool capture_pair(const DisplayRecoveryCoordinatorPlan& plan,
    const DisplayRecoveryCoordinatorExecutionHooks& hooks,
    std::vector<uint8_t>& observed, std::string* error) {
    observed.clear();
    const auto reader = hooks.current_topology ? hooks.current_topology :
        DisplayUninstallTopologyReader([](std::vector<uint8_t>& bytes, std::string* detail) {
            return capture_display_uninstall_topology(bytes, detail);
        });
    const auto ready = hooks.desktop_ready ? hooks.desktop_ready :
        TopologyReady(display_uninstall_desktop_ready);
    DisplayUninstallTopology target;
    if (!decode_display_uninstall_topology(plan.target_layout, target, error)) return false;
    std::vector<uint8_t> first, second;
    for (auto* sample : {&first, &second}) {
        if (!reader(*sample, error) || sample->empty())
            return fail(error, "cannot capture a complete desktop topology for the approved action");
        DisplayUninstallTopology current;
        if (!decode_display_uninstall_topology(*sample, current, error) ||
            !(current.desktop == target.desktop) || !ready(current.desktop, error))
            return fail(error, "layout action is not bound to the approved ready desktop context");
    }
    if (first != second)
        return fail(error, "independent topology samples differ; leave the approved action pending");
    observed = std::move(second);
    return true;
}

bool append_progress(DisplayDriverRecoveryReservation& reservation, HANDLE store,
    DisplayRecoveryCoordinatorJournal& journal, DisplayRecoveryCoordinatorRecordKind kind,
    uint32_t action_id, const std::vector<uint8_t>& payload, std::string* error) {
    if (!reservation.validate_unchanged(error) ||
        !append_display_recovery_coordinator_store(reservation, store, kind, action_id, payload, error)) return false;
    return load_display_recovery_coordinator_store(reservation, store, journal, error);
}

bool validate_completed_layout_actions(const DisplayRecoveryCoordinatorPlan& plan,
    const DisplayRecoveryCoordinatorJournal& journal, std::string* error) {
    const size_t completed = journal.records.size() / 3;
    for (size_t i = 0; i < completed; ++i) {
        const auto& action = plan.actions[i];
        const auto& intent = journal.records[i * 3];
        const auto& receipt = journal.records[i * 3 + 1];
        const auto& effect = journal.records[i * 3 + 2];
        if (action.kind == DisplayRecoveryCoordinatorActionKind::VerifyLayout) {
            const auto expected = make_evidence(action.kind, plan.target_layout);
            if (intent.payload != std::vector<uint8_t>{0x01} || expected.empty() ||
                receipt.kind != DisplayRecoveryCoordinatorRecordKind::ObservationReceipt ||
                receipt.payload != expected || effect.payload != expected)
                return fail(error, "completed read-only layout action lacks exact target-bound observations");
            continue;
        }
        if (action.kind == DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode ||
            action.kind == DisplayRecoveryCoordinatorActionKind::VerifySavedMode) {
            if (action.mode_target_index >= plan.mode_targets.size() ||
                intent.payload != std::vector<uint8_t>{0x01})
                return fail(error, "completed mode verification has no exact approved target or canonical intent");
            const auto expected = make_evidence(action.kind,
                encode_mode_value(plan.mode_targets[action.mode_target_index].value));
            if (expected.empty() ||
                receipt.kind != DisplayRecoveryCoordinatorRecordKind::ObservationReceipt ||
                receipt.payload != expected || effect.payload != expected)
                return fail(error, "completed mode verification lacks exact target-bound observations");
            continue;
        }
        if (is_mode_write(action.kind)) {
            if (action.mode_target_index >= plan.mode_targets.size() ||
                action.source_index >= plan.sources.size())
                return fail(error, "completed mode write has no exact approved source or target");
            std::array<uint8_t, 32> precondition{};
            if (!read_intent(intent, action.id, precondition))
                return fail(error, "completed mode write has an invalid durable pre-action precondition");
            const auto expected = make_evidence(action.kind,
                encode_mode_value(plan.mode_targets[action.mode_target_index].value));
            const bool receipt_valid = receipt.kind == DisplayRecoveryCoordinatorRecordKind::WorkerReceipt
                ? read_worker_receipt(receipt, action.id, precondition)
                : receipt.kind == DisplayRecoveryCoordinatorRecordKind::RecoveryReceipt && receipt.payload == expected;
            if (!receipt_valid || expected.empty() || effect.payload != expected)
                return fail(error, "completed mode write lacks a valid worker/adoption receipt and exact effect confirmation");
            continue;
        }
        std::array<uint8_t, 32> precondition{};
        if (!read_intent(intent, action.id, precondition))
            return fail(error, "completed layout write has an invalid durable pre-action precondition");
        const auto expected = make_evidence(action.kind, plan.target_layout);
        const bool receipt_valid = receipt.kind == DisplayRecoveryCoordinatorRecordKind::WorkerReceipt
            ? read_worker_receipt(receipt, action.id, precondition)
            : receipt.kind == DisplayRecoveryCoordinatorRecordKind::RecoveryReceipt && receipt.payload == expected;
        if (!receipt_valid || expected.empty() || effect.payload != expected)
            return fail(error, "completed layout write lacks a valid worker/adoption receipt and exact effect confirmation");
    }
    return true;
}

bool publish_recovery_receipt(DisplayDriverRecoveryReservation& reservation, HANDLE store,
    DisplayRecoveryCoordinatorJournal& journal, const DisplayRecoveryCoordinatorAction& action,
    const std::vector<uint8_t>& target, std::string* error) {
    const auto evidence = make_evidence(action.kind, target);
    return !evidence.empty() && append_progress(reservation, store, journal,
        DisplayRecoveryCoordinatorRecordKind::RecoveryReceipt, action.id, evidence, error);
}

bool layout_observation_matches(const std::vector<uint8_t>& bytes,
    const std::vector<uint8_t>& target, const std::array<uint8_t, 32>& precondition,
    bool& is_target, bool& is_precondition) {
    is_target = bytes == target;
    std::array<uint8_t, 32> digest{};
    is_precondition = sha256(bytes.data(), bytes.size(), digest) && digest == precondition;
    return true;
}

struct OwnedHandle {
    HANDLE value = nullptr;
    OwnedHandle() = default;
    explicit OwnedHandle(HANDLE handle) : value(handle) {}
    OwnedHandle(const OwnedHandle&) = delete;
    OwnedHandle& operator=(const OwnedHandle&) = delete;
    ~OwnedHandle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

struct WorkerMappingHeader {
    uint32_t magic = kWorkerMagic;
    uint32_t version = kProtocolVersion;
    uint32_t mapping_bytes = 0;
    uint32_t action_id = 0;
    DWORD parent_pid = 0;
    FILETIME parent_created{};
    DWORD worker_pid = 0;
    FILETIME worker_created{};
    LONG status = 0;
    DWORD system_error = 0;
    uint32_t result = 0;
    std::array<uint8_t, 32> plan_sha256{};
    std::array<uint8_t, 32> action_sha256{};
    std::array<uint8_t, 32> precondition_sha256{};
    uint32_t layout_bytes = 0;
};

struct ModeWorkerMappingHeader {
    uint32_t magic = kModeWorkerMagic;
    uint32_t version = kProtocolVersion;
    uint32_t mapping_bytes = 0;
    uint32_t action_id = 0;
    uint32_t plane = UINT32_MAX;
    DWORD parent_pid = 0;
    FILETIME parent_created{};
    DWORD worker_pid = 0;
    FILETIME worker_created{};
    volatile LONG status = 0;
    DWORD system_error = ERROR_SUCCESS;
    uint32_t result = 0;
    std::array<uint8_t, 32> plan_sha256{};
    std::array<uint8_t, 32> action_sha256{};
    std::array<uint8_t, 32> precondition_sha256{};
    char owner_sid[256]{};
    uint32_t session_id = 0;
    uint32_t boot_id = 0;
    uint32_t has_boot_id = 0;
    uint64_t authentication_id = 0;
    uint64_t paired_authentication_id = 0;
    wchar_t device[256]{};
    wchar_t monitor[512]{};
    LUID adapter{};
    PersistentModeSemanticValue precondition{};
    PersistentModeSemanticValue target{};
};
static_assert(std::is_trivially_copyable_v<ModeWorkerMappingHeader>);

std::wstring helper_path() {
    std::array<wchar_t, 32768> path{};
    const DWORD count = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!count || count >= path.size()) return {};
    return (std::filesystem::path(path.data()).parent_path() / L"chast-display-guard.exe").wstring();
}

bool filetime(HANDLE process, FILETIME& created) {
    FILETIME exited{}, kernel{}, user{};
    return GetProcessTimes(process, &created, &exited, &kernel, &user) != FALSE;
}

bool parse_inherited_handle(const wchar_t* text, HANDLE& handle) {
    if (!text || !*text) return false;
    uintptr_t value = 0;
    for (; *text; ++text) {
        if (*text < L'0' || *text > L'9' ||
            value > (std::numeric_limits<uintptr_t>::max() - (*text - L'0')) / 10) return false;
        value = value * 10 + (*text - L'0');
    }
    if (!value || value == std::numeric_limits<uintptr_t>::max()) return false;
    HANDLE candidate = reinterpret_cast<HANDLE>(value);
    DWORD flags = 0;
    if (!GetHandleInformation(candidate, &flags) || !(flags & HANDLE_FLAG_INHERIT)) return false;
    handle = candidate;
    return true;
}

struct ProcAttributes {
    std::vector<BYTE> storage;
    std::array<HANDLE, 1> inherited_handles{};
    std::array<HANDLE, 1> job_handles{};
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
    ~ProcAttributes() { if (list) DeleteProcThreadAttributeList(list); }
    bool init(HANDLE inherited, HANDLE job) {
        // UpdateProcThreadAttribute retains these lpValue addresses until the
        // attribute list is deleted, so keep both arrays in this owner.
        inherited_handles[0] = inherited;
        job_handles[0] = job;
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 2, 0, &bytes);
        storage.resize(bytes);
        auto* candidate = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(candidate, 2, 0, &bytes)) return false;
        list = candidate;
        return UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                inherited_handles.data(), sizeof(inherited_handles), nullptr, nullptr) != FALSE &&
            UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                job_handles.data(), sizeof(job_handles), nullptr, nullptr) != FALSE;
    }
};

} // namespace

bool create_display_recovery_coordinator_supervised_process(
    const std::wstring& executable, const std::wstring& command_line,
    HANDLE inherited_handle, HANDLE job, PROCESS_INFORMATION& process,
    std::string* error) {
    process = {};
    if (executable.empty() || executable.find(L'"') != std::wstring::npos ||
        !inherited_handle || inherited_handle == INVALID_HANDLE_VALUE ||
        !job || job == INVALID_HANDLE_VALUE)
        return fail(error, "supervised child process arguments are incomplete");
    DWORD inherited_flags = 0;
    if (!GetHandleInformation(inherited_handle, &inherited_flags) ||
        !(inherited_flags & HANDLE_FLAG_INHERIT))
        return fail(error, "the single child capability handle is not inheritable");
    ProcAttributes attributes;
    if (!attributes.init(inherited_handle, job))
        return fail(error, "cannot prepare the child handle whitelist and job assignment");
    std::wstring mutable_command = command_line;
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = attributes.list;
    BOOL in_job = FALSE;
    if (!IsProcessInJob(GetCurrentProcess(), nullptr, &in_job)) {
        const DWORD query_error = GetLastError();
        if (error) *error = "cannot determine coordinator job membership (Win32 " +
            std::to_string(query_error) + ")";
        return false;
    }
    const DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT |
        (in_job ? CREATE_BREAKAWAY_FROM_JOB : 0);
    if (!CreateProcessW(executable.c_str(), mutable_command.data(), nullptr, nullptr, TRUE, flags,
            nullptr, nullptr, &startup.StartupInfo, &process)) {
        const DWORD create_error = GetLastError();
        if (error) *error = "cannot create the suspended supervised child process (Win32 " +
            std::to_string(create_error) + ")";
        return false;
    }
    BOOL supervised = FALSE;
    if (!IsProcessInJob(process.hProcess, job, &supervised) || !supervised) {
        TerminateProcess(process.hProcess, 90);
        WaitForSingleObject(process.hProcess, kWorkerDrainMs);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        process = {};
        return fail(error, "supervised child process was not assigned to the supplied Job");
    }
    return true;
}

bool wait_display_recovery_coordinator_supervised_process(
    HANDLE process, HANDLE job, DWORD timeout_ms, DWORD drain_ms,
    DWORD& exit_code, std::string* error) {
    exit_code = 0;
    if (!process || process == INVALID_HANDLE_VALUE || !job || job == INVALID_HANDLE_VALUE)
        return fail(error, "supervised child wait requires a process and its dedicated Job");
    const DWORD waited = WaitForSingleObject(process, timeout_ms);
    if (waited == WAIT_OBJECT_0) {
        if (!GetExitCodeProcess(process, &exit_code)) {
            const DWORD code_error = GetLastError();
            if (error) *error = "cannot read supervised child exit status (Win32 " +
                std::to_string(code_error) + ")";
            return false;
        }
        if (error) error->clear();
        return true;
    }

    const DWORD wait_error = waited == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
    const DWORD termination_code = waited == WAIT_TIMEOUT ? 92 : 93;
    DWORD job_termination_error = ERROR_SUCCESS;
    if (!TerminateJobObject(job, termination_code)) {
        job_termination_error = GetLastError();
        const BOOL process_terminated = TerminateProcess(process, termination_code);
        const DWORD process_termination_error = process_terminated ? ERROR_SUCCESS : GetLastError();
        if (!process_terminated && WaitForSingleObject(process, 0) != WAIT_OBJECT_0) {
            if (error) *error = "cannot terminate supervised child (Job Win32 " +
                std::to_string(job_termination_error) + ", process Win32 " +
                std::to_string(process_termination_error) + ")";
            return false;
        }
    }
    const DWORD drained = WaitForSingleObject(process, drain_ms);
    if (drained != WAIT_OBJECT_0) {
        const DWORD drain_error = drained == WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
        if (error) *error = "supervised child did not exit after termination (Job Win32 " +
            std::to_string(job_termination_error) + ", drain Win32 " +
            std::to_string(drain_error) + ")";
        return false;
    }
    if (waited == WAIT_TIMEOUT)
        return fail(error, "supervised display helper timed out; pending recovery remains retryable");
    if (waited == WAIT_FAILED && error)
        *error = "waiting for supervised child failed (Win32 " + std::to_string(wait_error) + ")";
    else if (error)
        *error = "supervised child returned an unexpected wait result";
    return false;
}

bool launch_display_recovery_coordinator_layout_worker(const std::vector<uint8_t>& target,
    const std::array<uint8_t, 32>& plan_sha256,
    const std::array<uint8_t, 32>& action_sha256, uint32_t action_id,
    const std::array<uint8_t, 32>& precondition,
    DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string* error) {
    receipt = {};
    if (target.empty() || target.size() > kMaxLayoutBytes ||
        target.size() > UINT32_MAX - sizeof(WorkerMappingHeader))
        return fail(error, "approved layout is outside the bounded helper handoff");
    const size_t bytes = sizeof(WorkerMappingHeader) + target.size();
    OwnedHandle section(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        static_cast<DWORD>(uint64_t(bytes) >> 32), static_cast<DWORD>(bytes), nullptr));
    if (!section.value) return fail(error, "cannot allocate the isolated layout worker request");
    auto* mapping = static_cast<uint8_t*>(MapViewOfFile(section.value, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, bytes));
    if (!mapping) return fail(error, "cannot map the isolated layout worker request");
    auto* header = reinterpret_cast<WorkerMappingHeader*>(mapping);
    *header = {};
    header->mapping_bytes = static_cast<uint32_t>(bytes);
    header->action_id = action_id;
    header->parent_pid = GetCurrentProcessId();
    header->layout_bytes = static_cast<uint32_t>(target.size());
    header->plan_sha256 = plan_sha256;
    header->action_sha256 = action_sha256;
    header->precondition_sha256 = precondition;
    OwnedHandle parent(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, header->parent_pid));
    if (!parent.value || !filetime(parent.value, header->parent_created)) {
        UnmapViewOfFile(mapping);
        return fail(error, "cannot bind the layout worker to its live coordinator process");
    }
    std::memcpy(mapping + sizeof(WorkerMappingHeader), target.data(), target.size());

    OwnedHandle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job.value || !SetInformationJobObject(job.value, JobObjectExtendedLimitInformation,
            &limits, sizeof(limits))) {
        UnmapViewOfFile(mapping);
        return fail(error, "cannot establish kill-on-owner-close layout worker supervision");
    }
    OwnedHandle inherited;
    if (!DuplicateHandle(GetCurrentProcess(), section.value, GetCurrentProcess(), &inherited.value,
            FILE_MAP_READ | FILE_MAP_WRITE, TRUE, 0)) {
        UnmapViewOfFile(mapping);
        return fail(error, "cannot create the restricted layout worker capability handle");
    }
    const auto executable = helper_path();
    if (executable.empty() || executable.find(L'"') != std::wstring::npos) {
        UnmapViewOfFile(mapping);
        return fail(error, "cannot locate the fixed display helper");
    }
    std::wstring command = L"\"" + executable + L"\" --recovery-layout-worker " +
        std::to_wstring(reinterpret_cast<uintptr_t>(inherited.value));
    PROCESS_INFORMATION process{};
    if (!create_display_recovery_coordinator_supervised_process(executable, command,
            inherited.value, job.value, process, error)) {
        UnmapViewOfFile(mapping);
        return false;
    }
    OwnedHandle worker(process.hProcess), thread(process.hThread);
    CloseHandle(inherited.value);
    inherited.value = nullptr;
    FILETIME worker_created{};
    if (!filetime(worker.value, worker_created) || ResumeThread(thread.value) == DWORD(-1)) {
        TerminateJobObject(job.value, 91);
        WaitForSingleObject(worker.value, kWorkerDrainMs);
        UnmapViewOfFile(mapping);
        return fail(error, "cannot start the supervised display recovery worker");
    }
    DWORD exit_code = 99;
    if (!wait_display_recovery_coordinator_supervised_process(
            worker.value, job.value, kWorkerTimeoutMs, kWorkerDrainMs, exit_code, error)) {
        UnmapViewOfFile(mapping);
        return false;
    }
    receipt.process_id = process.dwProcessId;
    receipt.process_created = worker_created;
    receipt.exit_code = exit_code;
    receipt.result = static_cast<DisplayRecoveryCoordinatorWorkerResult>(InterlockedCompareExchange(&header->status, 0, 0));
    receipt.system_error = header->system_error;
    receipt.precondition_sha256 = precondition;
    if (header->worker_pid != process.dwProcessId ||
        CompareFileTime(&header->worker_created, &worker_created) != 0 ||
        (receipt.result != DisplayRecoveryCoordinatorWorkerResult::Submitted &&
         receipt.result != DisplayRecoveryCoordinatorWorkerResult::AlreadyTarget) || exit_code != 0)
    {
        UnmapViewOfFile(mapping);
        return fail(error, "display recovery helper did not report a completed conditional layout submission");
    }
    UnmapViewOfFile(mapping);
    return true;
}

bool launch_display_recovery_coordinator_mode_worker(
    const DisplayRecoveryCoordinatorModeWorkerRequest& request,
    DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string* error) {
    receipt = {};
    if (error) error->clear();
    const auto has_digest = [](const std::array<uint8_t, 32>& digest) {
        return std::any_of(digest.begin(), digest.end(), [](uint8_t byte) { return byte != 0; });
    };
    const auto& semantics = request.semantics;
    const auto& desktop = request.desktop_context;
    if (request.plane > 1 || !request.action_id || semantics.device.empty() || semantics.device.size() >= 256 ||
        semantics.monitor.empty() || semantics.monitor.size() >= 512 ||
        semantics.device.find(L'\0') != std::wstring::npos || semantics.monitor.find(L'\0') != std::wstring::npos ||
        desktop.owner_sid.empty() || desktop.owner_sid.size() >= 256 ||
        desktop.owner_sid.find('\0') != std::string::npos || !desktop.session_id || !desktop.has_boot_id ||
        !has_digest(request.plan_sha256) || !has_digest(request.action_sha256) ||
        !has_digest(request.precondition_sha256))
        return fail(error, "approved mode helper request is incomplete or outside its bounds");
    const auto precondition_bytes = encode_mode_value(request.precondition);
    std::array<uint8_t, 32> precondition_digest{};
    if (!sha256(precondition_bytes.data(), precondition_bytes.size(), precondition_digest) ||
        precondition_digest != request.precondition_sha256)
        return fail(error, "approved mode helper precondition digest does not bind its exact mode value");

    OwnedHandle section(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        0, sizeof(ModeWorkerMappingHeader), nullptr));
    if (!section.value) return fail(error, "cannot allocate the isolated mode worker request");
    auto* mapping = static_cast<ModeWorkerMappingHeader*>(MapViewOfFile(section.value,
        FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(ModeWorkerMappingHeader)));
    if (!mapping) return fail(error, "cannot map the isolated mode worker request");
    *mapping = {};
    mapping->mapping_bytes = sizeof(ModeWorkerMappingHeader);
    mapping->action_id = request.action_id;
    mapping->plane = request.plane;
    mapping->parent_pid = GetCurrentProcessId();
    mapping->plan_sha256 = request.plan_sha256;
    mapping->action_sha256 = request.action_sha256;
    mapping->precondition_sha256 = request.precondition_sha256;
    std::copy(desktop.owner_sid.begin(), desktop.owner_sid.end(), mapping->owner_sid);
    mapping->session_id = desktop.session_id;
    mapping->boot_id = desktop.boot_id;
    mapping->has_boot_id = desktop.has_boot_id ? 1u : 0u;
    mapping->authentication_id = desktop.authentication_id;
    mapping->paired_authentication_id = desktop.paired_authentication_id;
    std::copy(semantics.device.begin(), semantics.device.end(), mapping->device);
    std::copy(semantics.monitor.begin(), semantics.monitor.end(), mapping->monitor);
    mapping->adapter = semantics.adapter;
    mapping->precondition = request.precondition;
    mapping->target = request.target;
    OwnedHandle parent(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, mapping->parent_pid));
    if (!parent.value || !filetime(parent.value, mapping->parent_created)) {
        UnmapViewOfFile(mapping);
        return fail(error, "cannot bind the mode worker to its live coordinator process");
    }

    OwnedHandle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job.value || !SetInformationJobObject(job.value, JobObjectExtendedLimitInformation,
            &limits, sizeof(limits))) {
        UnmapViewOfFile(mapping);
        return fail(error, "cannot establish kill-on-owner-close mode worker supervision");
    }
    OwnedHandle inherited;
    if (!DuplicateHandle(GetCurrentProcess(), section.value, GetCurrentProcess(), &inherited.value,
            FILE_MAP_READ | FILE_MAP_WRITE, TRUE, 0)) {
        UnmapViewOfFile(mapping);
        return fail(error, "cannot create the restricted mode worker capability handle");
    }
    const auto executable = helper_path();
    if (executable.empty() || executable.find(L'"') != std::wstring::npos) {
        UnmapViewOfFile(mapping);
        return fail(error, "cannot locate the fixed display helper");
    }
    std::wstring command = L"\"" + executable + L"\" --recovery-mode-worker " +
        std::to_wstring(reinterpret_cast<uintptr_t>(inherited.value));
    PROCESS_INFORMATION process{};
    if (!create_display_recovery_coordinator_supervised_process(executable, command,
            inherited.value, job.value, process, error)) {
        UnmapViewOfFile(mapping);
        return false;
    }
    OwnedHandle worker(process.hProcess), thread(process.hThread);
    CloseHandle(inherited.value);
    inherited.value = nullptr;
    FILETIME worker_created{};
    if (!filetime(worker.value, worker_created) || ResumeThread(thread.value) == DWORD(-1)) {
        TerminateJobObject(job.value, 91);
        WaitForSingleObject(worker.value, kWorkerDrainMs);
        UnmapViewOfFile(mapping);
        return fail(error, "cannot start the supervised display recovery mode worker");
    }
    DWORD exit_code = 99;
    if (!wait_display_recovery_coordinator_supervised_process(
            worker.value, job.value, kWorkerTimeoutMs, kWorkerDrainMs, exit_code, error)) {
        UnmapViewOfFile(mapping);
        return false;
    }
    receipt.process_id = process.dwProcessId;
    receipt.process_created = worker_created;
    receipt.exit_code = exit_code;
    receipt.result = static_cast<DisplayRecoveryCoordinatorWorkerResult>(
        InterlockedCompareExchange(&mapping->status, 0, 0));
    receipt.system_error = mapping->system_error;
    receipt.precondition_sha256 = request.precondition_sha256;
    if (mapping->worker_pid != process.dwProcessId ||
        CompareFileTime(&mapping->worker_created, &worker_created) != 0 ||
        (receipt.result != DisplayRecoveryCoordinatorWorkerResult::Submitted &&
         receipt.result != DisplayRecoveryCoordinatorWorkerResult::AlreadyTarget) || exit_code != 0) {
        UnmapViewOfFile(mapping);
        return fail(error, "display mode helper did not report a completed conditional mode write");
    }
    UnmapViewOfFile(mapping);
    return true;
}

namespace {

bool exact_output_identity(const DisplayUninstallTopology& current,
    const DisplayUninstallTopology& target) {
    if (current.layout.paths.size() != target.layout.paths.size() ||
        current.interfaces.size() != target.interfaces.size() ||
        current.instances.size() != target.instances.size()) return false;
    std::vector<bool> matched(current.layout.paths.size(), false);
    for (size_t i = 0; i < target.layout.paths.size(); ++i) {
        size_t found = current.layout.paths.size();
        for (size_t j = 0; j < current.instances.size(); ++j) {
            if (!matched[j] && _wcsicmp(current.instances[j].c_str(), target.instances[i].c_str()) == 0 &&
                _wcsicmp(current.interfaces[j].c_str(), target.interfaces[i].c_str()) == 0) {
                if (found != current.layout.paths.size()) return false;
                found = j;
            }
        }
        if (found == current.layout.paths.size()) return false;
        const auto& a = current.layout.paths[found];
        const auto& b = target.layout.paths[i];
        if (!same_luid(a.sourceInfo.adapterId, b.sourceInfo.adapterId) ||
            a.sourceInfo.id != b.sourceInfo.id || !same_luid(a.targetInfo.adapterId, b.targetInfo.adapterId) ||
            a.targetInfo.id != b.targetInfo.id) return false;
        matched[found] = true;
    }
    return std::all_of(matched.begin(), matched.end(), [](bool value) { return value; });
}

int worker_fail(WorkerMappingHeader* header, uint32_t result, DWORD error, int exit_code) {
    header->system_error = error;
    header->result = result;
    InterlockedExchange(&header->status, static_cast<LONG>(result));
    return exit_code;
}

} // namespace

int run_display_recovery_coordinator_layout_worker(int argc, wchar_t** argv) {
    if (argc != 3 || std::wstring(argv[1]) != L"--recovery-layout-worker" ||
        !process_is_elevated_administrator()) return 2;
    HANDLE section = nullptr;
    if (!parse_inherited_handle(argv[2], section)) return 2;
    MEMORY_BASIC_INFORMATION memory{};
    auto* mapping = static_cast<uint8_t*>(MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
    if (!mapping || !VirtualQuery(mapping, &memory, sizeof(memory))) {
        if (mapping) UnmapViewOfFile(mapping);
        return 3;
    }
    auto* header = reinterpret_cast<WorkerMappingHeader*>(mapping);
    const size_t mapped = memory.RegionSize;
    const size_t offset = sizeof(WorkerMappingHeader);
    if (header->magic != kWorkerMagic || header->version != kProtocolVersion ||
        header->mapping_bytes < offset || header->mapping_bytes > mapped ||
        !header->parent_pid || header->action_id == 0 || !header->layout_bytes ||
        header->layout_bytes > kMaxLayoutBytes || header->layout_bytes != header->mapping_bytes - offset) {
        UnmapViewOfFile(mapping);
        return 3;
    }
    header->worker_pid = GetCurrentProcessId();
    if (!filetime(GetCurrentProcess(), header->worker_created)) {
        const int code = worker_fail(header, static_cast<uint32_t>(DisplayRecoveryCoordinatorWorkerResult::Failed),
            GetLastError(), 4);
        UnmapViewOfFile(mapping);
        return code;
    }
    InterlockedExchange(&header->status, 1);
    OwnedHandle parent(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, header->parent_pid));
    FILETIME parent_created{};
    DWORD parent_session = 0, own_session = 0;
    if (!parent.value || !filetime(parent.value, parent_created) ||
        CompareFileTime(&parent_created, &header->parent_created) != 0 ||
        WaitForSingleObject(parent.value, 0) != WAIT_TIMEOUT ||
        !ProcessIdToSessionId(header->parent_pid, &parent_session) ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &own_session) || parent_session != own_session) {
        const int code = worker_fail(header, static_cast<uint32_t>(DisplayRecoveryCoordinatorWorkerResult::Rejected),
            ERROR_ACCESS_DENIED, 5);
        UnmapViewOfFile(mapping);
        return code;
    }
    std::array<uint8_t, 32> nonzero{};
    const auto has_digest = [&](const std::array<uint8_t, 32>& value) {
        return value != nonzero;
    };
    std::vector<uint8_t> target(mapping + offset, mapping + header->mapping_bytes);
    DisplayUninstallTopology wanted;
    DisplayUninstallDesktopContext live;
    std::vector<uint8_t> current;
    if (!has_digest(header->plan_sha256) || !has_digest(header->action_sha256) ||
        !has_digest(header->precondition_sha256) ||
        !decode_display_uninstall_topology(target, wanted, nullptr) ||
        !read_display_uninstall_context(live, nullptr) || !(live == wanted.desktop) ||
        !display_uninstall_desktop_ready(live, nullptr) ||
        !capture_display_uninstall_topology(current, nullptr)) {
        const int code = worker_fail(header, static_cast<uint32_t>(DisplayRecoveryCoordinatorWorkerResult::Rejected),
            ERROR_INVALID_DATA, 6);
        UnmapViewOfFile(mapping);
        return code;
    }
    const auto hash_matches = [&](const std::vector<uint8_t>& bytes) {
        std::array<uint8_t, 32> digest{};
        return sha256(bytes.data(), bytes.size(), digest) && digest == header->precondition_sha256;
    };
    DisplayUninstallTopology current_topology;
    if (!decode_display_uninstall_topology(current, current_topology, nullptr) ||
        !(current_topology.desktop == wanted.desktop) || !exact_output_identity(current_topology, wanted)) {
        const int code = worker_fail(header, static_cast<uint32_t>(DisplayRecoveryCoordinatorWorkerResult::Rejected),
            ERROR_INVALID_STATE, 7);
        UnmapViewOfFile(mapping);
        return code;
    }
    if (current == target) {
        const int code = worker_fail(header, static_cast<uint32_t>(DisplayRecoveryCoordinatorWorkerResult::AlreadyTarget),
            ERROR_SUCCESS, 0);
        UnmapViewOfFile(mapping);
        return code;
    }
    if (!hash_matches(current)) {
        const int code = worker_fail(header, static_cast<uint32_t>(DisplayRecoveryCoordinatorWorkerResult::Rejected),
            ERROR_REVISION_MISMATCH, 8);
        UnmapViewOfFile(mapping);
        return code;
    }
    auto candidate = wanted.layout;
    LONG status = SetDisplayConfig(static_cast<UINT>(candidate.paths.size()), candidate.paths.data(),
        static_cast<UINT>(candidate.modes.size()), candidate.modes.data(),
        SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG);
    if (status != ERROR_SUCCESS) {
        const int code = worker_fail(header, static_cast<uint32_t>(DisplayRecoveryCoordinatorWorkerResult::Failed),
            static_cast<DWORD>(status), 9);
        UnmapViewOfFile(mapping);
        return code;
    }
    current.clear();
    if (!capture_display_uninstall_topology(current, nullptr) || !hash_matches(current)) {
        const int code = worker_fail(header, static_cast<uint32_t>(DisplayRecoveryCoordinatorWorkerResult::Rejected),
            ERROR_REVISION_MISMATCH, 10);
        UnmapViewOfFile(mapping);
        return code;
    }
    candidate = wanted.layout;
    status = SetDisplayConfig(static_cast<UINT>(candidate.paths.size()), candidate.paths.data(),
        static_cast<UINT>(candidate.modes.size()), candidate.modes.data(),
        SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG);
    if (status != ERROR_SUCCESS) {
        const int code = worker_fail(header, static_cast<uint32_t>(DisplayRecoveryCoordinatorWorkerResult::Failed),
            static_cast<DWORD>(status), 11);
        UnmapViewOfFile(mapping);
        return code;
    }
    const int code = worker_fail(header, static_cast<uint32_t>(DisplayRecoveryCoordinatorWorkerResult::Submitted),
        ERROR_SUCCESS, 0);
    UnmapViewOfFile(mapping);
    return code;
}

int run_display_recovery_coordinator_mode_worker(int argc, wchar_t** argv) {
    if (argc != 3 || std::wstring(argv[1]) != L"--recovery-mode-worker" ||
        !process_is_elevated_administrator()) return 2;
    HANDLE section = nullptr;
    if (!parse_inherited_handle(argv[2], section)) return 2;
    MEMORY_BASIC_INFORMATION memory{};
    auto* mapping = static_cast<uint8_t*>(MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
    if (!mapping || !VirtualQuery(mapping, &memory, sizeof(memory))) {
        if (mapping) UnmapViewOfFile(mapping);
        return 3;
    }
    auto* header = reinterpret_cast<ModeWorkerMappingHeader*>(mapping);
    const auto finish = [&](DisplayRecoveryCoordinatorWorkerResult result, DWORD system_error, int exit_code) {
        header->system_error = system_error;
        header->result = static_cast<uint32_t>(result);
        InterlockedExchange(&header->status, static_cast<LONG>(result));
        return exit_code;
    };
    const size_t mapping_bytes = sizeof(ModeWorkerMappingHeader);
    if (header->magic != kModeWorkerMagic || header->version != kProtocolVersion ||
        header->mapping_bytes != mapping_bytes || mapping_bytes > memory.RegionSize ||
        !header->action_id || header->plane > 1) {
        UnmapViewOfFile(mapping);
        return 3;
    }
    header->worker_pid = GetCurrentProcessId();
    if (!filetime(GetCurrentProcess(), header->worker_created)) {
        const DWORD error = GetLastError();
        const int code = finish(DisplayRecoveryCoordinatorWorkerResult::Failed, error, 4);
        UnmapViewOfFile(mapping);
        return code;
    }
    InterlockedExchange(&header->status, static_cast<LONG>(DisplayRecoveryCoordinatorWorkerResult::None));
    const auto has_digest = [](const std::array<uint8_t, 32>& digest) {
        return std::any_of(digest.begin(), digest.end(), [](uint8_t byte) { return byte != 0; });
    };
    const auto device_end = std::find(std::begin(header->device), std::end(header->device), L'\0');
    const auto monitor_end = std::find(std::begin(header->monitor), std::end(header->monitor), L'\0');
    const auto owner_sid_end = std::find(std::begin(header->owner_sid), std::end(header->owner_sid), '\0');
    if (device_end == std::begin(header->device) || device_end == std::end(header->device) ||
        monitor_end == std::begin(header->monitor) || monitor_end == std::end(header->monitor) ||
        owner_sid_end == std::begin(header->owner_sid) || owner_sid_end == std::end(header->owner_sid) ||
        !header->session_id || header->has_boot_id != 1 ||
        !has_digest(header->plan_sha256) || !has_digest(header->action_sha256) ||
        !has_digest(header->precondition_sha256)) {
        const int code = finish(DisplayRecoveryCoordinatorWorkerResult::Rejected, ERROR_INVALID_DATA, 5);
        UnmapViewOfFile(mapping);
        return code;
    }
    std::array<uint8_t, 32> precondition_digest{};
    const auto precondition_bytes = encode_mode_value(header->precondition);
    if (!sha256(precondition_bytes.data(), precondition_bytes.size(), precondition_digest) ||
        precondition_digest != header->precondition_sha256) {
        const int code = finish(DisplayRecoveryCoordinatorWorkerResult::Rejected, ERROR_INVALID_DATA, 5);
        UnmapViewOfFile(mapping);
        return code;
    }

    DisplayUninstallDesktopContext expected_desktop;
    expected_desktop.owner_sid.assign(std::begin(header->owner_sid), owner_sid_end);
    expected_desktop.session_id = header->session_id;
    expected_desktop.authentication_id = header->authentication_id;
    expected_desktop.boot_id = header->boot_id;
    expected_desktop.has_boot_id = header->has_boot_id != 0;
    expected_desktop.paired_authentication_id = header->paired_authentication_id;

    OwnedHandle parent(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, header->parent_pid));
    FILETIME parent_created{};
    DWORD parent_session = 0, worker_session = 0;
    if (!parent.value || !filetime(parent.value, parent_created) ||
        CompareFileTime(&parent_created, &header->parent_created) != 0 ||
        WaitForSingleObject(parent.value, 0) != WAIT_TIMEOUT ||
        !ProcessIdToSessionId(header->parent_pid, &parent_session) ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &worker_session) || parent_session != worker_session ||
        parent_session != expected_desktop.session_id || worker_session != expected_desktop.session_id) {
        const int code = finish(DisplayRecoveryCoordinatorWorkerResult::Rejected, ERROR_ACCESS_DENIED, 6);
        UnmapViewOfFile(mapping);
        return code;
    }
    const auto desktop_context_ready = [&]() {
        DisplayUninstallDesktopContext current;
        return read_display_uninstall_context(current, nullptr) && current == expected_desktop &&
            display_uninstall_desktop_ready(expected_desktop, nullptr);
    };
    if (!desktop_context_ready()) {
        const int code = finish(DisplayRecoveryCoordinatorWorkerResult::Rejected, ERROR_ACCESS_DENIED, 6);
        UnmapViewOfFile(mapping);
        return code;
    }

    PersistentDisplayModeSemantics semantics;
    semantics.device.assign(std::begin(header->device), device_end);
    semantics.monitor.assign(std::begin(header->monitor), monitor_end);
    semantics.adapter = header->adapter;
    PersistentModePlaneWriteResult write_result = PersistentModePlaneWriteResult::Rejected;
    LONG change_status = DISP_CHANGE_FAILED;
    std::string error;
    const bool written = conditionally_write_persistent_display_mode_plane(semantics, header->plane,
        header->precondition, header->target, write_result, &change_status, &error);
    if (!desktop_context_ready()) {
        const int code = finish(DisplayRecoveryCoordinatorWorkerResult::Failed, ERROR_INVALID_STATE, 8);
        UnmapViewOfFile(mapping);
        return code;
    }
    if (written && write_result == PersistentModePlaneWriteResult::Submitted) {
        const int code = finish(DisplayRecoveryCoordinatorWorkerResult::Submitted, ERROR_SUCCESS, 0);
        UnmapViewOfFile(mapping);
        return code;
    }
    if (written && write_result == PersistentModePlaneWriteResult::AlreadyTarget) {
        const int code = finish(DisplayRecoveryCoordinatorWorkerResult::AlreadyTarget, ERROR_SUCCESS, 0);
        UnmapViewOfFile(mapping);
        return code;
    }
    const bool uncertain_failure = write_result == PersistentModePlaneWriteResult::Failed;
    const DWORD system_error = uncertain_failure ? ERROR_GEN_FAILURE : ERROR_REVISION_MISMATCH;
    const int code = finish(uncertain_failure ? DisplayRecoveryCoordinatorWorkerResult::Failed
        : DisplayRecoveryCoordinatorWorkerResult::Rejected, system_error, uncertain_failure ? 8 : 7);
    UnmapViewOfFile(mapping);
    return code;
}

bool execute_display_recovery_coordinator_plan(
    DisplayDriverRecoveryReservation& reservation, HANDLE store,
    DisplayRecoveryCoordinatorExecutionResult& result, std::string* error,
    const DisplayRecoveryCoordinatorExecutionHooks& hooks) {
    result = {};
    if (error) error->clear();
    if (!reservation.active() || !store || store == INVALID_HANDLE_VALUE)
        return fail(error, "coordinated execution requires a live source reservation and writable pending-plan handle");
    DisplayRecoveryCoordinatorJournal journal;
    if (!load_display_recovery_coordinator_store(reservation, store, journal, error)) return false;
    DisplayRecoveryCoordinatorPlan plan;
    if (!decode_display_recovery_coordinator_plan(journal.canonical_plan_bytes, plan, error)) return false;
    if (plan.actions.empty() || !std::all_of(plan.actions.begin(), plan.actions.end(), [](const auto& action) {
            return is_supported_action(action.kind);
        }))
        return fail(error, "coordinated execution currently accepts RestoreLayout and read-only layout/mode verification actions only");
    DisplayRecoveryCoordinatorApproval approval;
    if (!validate_display_recovery_coordinator_approval(reservation, store, approval, error)) return false;
    if (!validate_completed_layout_actions(plan, journal, error)) return false;

    result.total_actions = static_cast<uint32_t>(plan.actions.size());
    for (;;) {
        const size_t action_index = journal.records.size() / 3;
        const uint32_t stage = static_cast<uint32_t>(journal.records.size() % 3);
        result.completed_actions = static_cast<uint32_t>(action_index);
        if (action_index == plan.actions.size()) {
            result.complete = true;
            result.sources_remain_pending = true;
            if (error) error->clear();
            return true;
        }
        const auto& action = plan.actions[action_index];
        if (!reservation.validate_unchanged(error)) return false;
        if (action.kind == DisplayRecoveryCoordinatorActionKind::VerifyLayout) {
            if (stage == 0) {
                if (!append_progress(reservation, store, journal,
                        DisplayRecoveryCoordinatorRecordKind::ActionIntent, action.id, {0x01}, error)) return false;
                continue;
            }
            if (stage == 1) {
                std::vector<uint8_t> first, second;
                if (!capture_pair(plan, hooks, first, error) || first != plan.target_layout ||
                    !capture_pair(plan, hooks, second, error) || second != first)
                    return fail(error, "approved layout verification is not yet stable at the exact target");
                const auto evidence = make_evidence(action.kind, second);
                if (evidence.empty() || !append_progress(reservation, store, journal,
                        DisplayRecoveryCoordinatorRecordKind::ObservationReceipt, action.id, evidence, error)) return false;
                continue;
            }
            if (journal.records.empty() || journal.records.back().kind !=
                    DisplayRecoveryCoordinatorRecordKind::ObservationReceipt) return fail(error,
                        "layout verification cannot resume without its durable observation receipt");
            const auto receipt = journal.records.back().payload;
            std::vector<uint8_t> first, second;
            if (!capture_pair(plan, hooks, first, error) || first != plan.target_layout ||
                !capture_pair(plan, hooks, second, error) || second != first ||
                make_evidence(action.kind, second) != receipt)
                return fail(error, "independent layout confirmation differs from its durable observation receipt");
            if (!append_progress(reservation, store, journal,
                    DisplayRecoveryCoordinatorRecordKind::EffectConfirmed, action.id, receipt, error)) return false;
            continue;
        }
        if (action.kind == DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode ||
            action.kind == DisplayRecoveryCoordinatorActionKind::VerifySavedMode) {
            if (stage == 0) {
                if (!append_progress(reservation, store, journal,
                        DisplayRecoveryCoordinatorRecordKind::ActionIntent, action.id, {0x01}, error)) return false;
                continue;
            }
            if (stage == 1) {
                std::vector<uint8_t> first, second;
                if (!observe_mode(reservation, plan, action, hooks, hooks.mode_backend, first, error) ||
                    !observe_mode(reservation, plan, action, hooks, hooks.mode_backend, second, error) ||
                    first != second)
                    return fail(error, "approved mode verification is not yet stable at its exact target");
                if (!append_progress(reservation, store, journal,
                        DisplayRecoveryCoordinatorRecordKind::ObservationReceipt, action.id, first, error)) return false;
                continue;
            }
            if (journal.records.empty() || journal.records.back().kind !=
                    DisplayRecoveryCoordinatorRecordKind::ObservationReceipt)
                return fail(error, "mode verification cannot resume without its durable observation receipt");
            const auto receipt = journal.records.back().payload;
            std::vector<uint8_t> first, second;
            if (!observe_mode(reservation, plan, action, hooks, hooks.mode_backend, first, error) ||
                !observe_mode(reservation, plan, action, hooks, hooks.mode_backend, second, error) ||
                first != second || first != receipt)
                return fail(error, "independent mode confirmation differs from its durable observation receipt");
            if (!append_progress(reservation, store, journal,
                    DisplayRecoveryCoordinatorRecordKind::EffectConfirmed, action.id, receipt, error)) return false;
            continue;
        }

        if (is_mode_write(action.kind)) {
            if (action.mode_target_index >= plan.mode_targets.size())
                return fail(error, "mode write action has no exact approved target");
            const uint32_t plane = mode_action_plane(action.kind);
            const auto& target = plan.mode_targets[action.mode_target_index];
            if (target.plane != plane)
                return fail(error, "mode write action names the wrong persistent mode plane");

            std::array<uint8_t, 32> precondition{};
            if (stage == 0) {
                DisplayDriverRecoveryPersistentModeObservation before;
                if (!observe_mode_state(reservation, plan, action, plane, hooks,
                        hooks.mode_backend, before, error)) return false;
                const auto before_bytes = encode_mode_value(before.observed.planes[plane]);
                if (!sha256(before_bytes.data(), before_bytes.size(), precondition))
                    return fail(error, "cannot establish a stable pre-action mode-plane digest");
                if (!append_progress(reservation, store, journal,
                        DisplayRecoveryCoordinatorRecordKind::ActionIntent, action.id,
                        make_intent(action.id, precondition), error)) return false;
                continue;
            }
            if (!read_intent(journal.records[action_index * 3], action.id, precondition))
                return fail(error, "pending mode intent has no valid exact pre-action digest; preserve the plan");

            if (journal.records.size() == action_index * 3 + 1) {
                DisplayDriverRecoveryPersistentModeObservation current;
                if (!observe_mode_state(reservation, plan, action, plane, hooks,
                        hooks.mode_backend, current, error)) return false;
                const auto& current_value = current.observed.planes[plane];
                const auto current_bytes = encode_mode_value(current_value);
                std::array<uint8_t, 32> current_digest{};
                if (!sha256(current_bytes.data(), current_bytes.size(), current_digest))
                    return fail(error, "cannot hash the current identity-bound mode plane");
                if (current_value == target.value) {
                    const auto evidence = make_evidence(action.kind, current_bytes);
                    if (evidence.empty() || !append_progress(reservation, store, journal,
                            DisplayRecoveryCoordinatorRecordKind::RecoveryReceipt, action.id, evidence, error))
                        return false;
                    continue;
                }
                if (current_digest != precondition)
                    return fail(error, "current mode plane matches neither its durable precondition nor the approved target; preserve pending recovery");

                DisplayRecoveryCoordinatorModeWorkerRequest request;
                request.semantics = current.semantics;
                DisplayUninstallTopology approved_layout;
                if (!decode_display_uninstall_topology(plan.target_layout, approved_layout, error)) return false;
                request.desktop_context = approved_layout.desktop;
                request.plane = plane;
                request.precondition = current_value;
                request.target = target.value;
                request.action_id = action.id;
                request.plan_sha256 = journal.plan_sha256;
                request.action_sha256 = action.target_sha256;
                request.precondition_sha256 = precondition;
                DisplayRecoveryCoordinatorWorkerReceipt worker_receipt;
                const auto launch = hooks.launch_mode_worker ? hooks.launch_mode_worker :
                    std::function<bool(const DisplayRecoveryCoordinatorModeWorkerRequest&,
                        DisplayRecoveryCoordinatorWorkerReceipt&, std::string*)>(
                            launch_display_recovery_coordinator_mode_worker);
                const bool launched = launch(request, worker_receipt, error);

                DisplayDriverRecoveryPersistentModeObservation after;
                if (!observe_mode_state(reservation, plan, action, plane, hooks,
                        hooks.mode_backend, after, error)) return false;
                const auto& after_value = after.observed.planes[plane];
                const auto after_bytes = encode_mode_value(after_value);
                std::array<uint8_t, 32> after_digest{};
                if (!sha256(after_bytes.data(), after_bytes.size(), after_digest))
                    return fail(error, "cannot hash the mode plane after helper completion");
                if (!launched || worker_receipt.result == DisplayRecoveryCoordinatorWorkerResult::None) {
                    if (after_value == target.value) {
                        const auto evidence = make_evidence(action.kind, after_bytes);
                        if (evidence.empty() || !append_progress(reservation, store, journal,
                                DisplayRecoveryCoordinatorRecordKind::RecoveryReceipt, action.id, evidence, error))
                            return false;
                        continue;
                    }
                    return fail(error, after_digest == precondition
                        ? "mode helper did not complete; the pre-action plane is intact and this intent may be retried"
                        : "mode helper outcome is unknown; preserve the pending action for read-only review");
                }
                if (worker_receipt.precondition_sha256 != precondition || !worker_receipt.process_id ||
                    (worker_receipt.process_created.dwLowDateTime == 0 && worker_receipt.process_created.dwHighDateTime == 0) ||
                    worker_receipt.exit_code != 0 ||
                    (worker_receipt.result != DisplayRecoveryCoordinatorWorkerResult::Submitted &&
                     worker_receipt.result != DisplayRecoveryCoordinatorWorkerResult::AlreadyTarget))
                    return fail(error, "mode worker receipt is not bound to the exact intent and process identity");
                const auto receipt_bytes = make_worker_receipt(action.id, worker_receipt);
                if (!append_progress(reservation, store, journal,
                        DisplayRecoveryCoordinatorRecordKind::WorkerReceipt, action.id, receipt_bytes, error)) return false;
                continue;
            }

            const auto& receipt = journal.records[action_index * 3 + 1];
            const auto expected = make_evidence(action.kind, encode_mode_value(target.value));
            if (receipt.kind == DisplayRecoveryCoordinatorRecordKind::WorkerReceipt) {
                if (!read_worker_receipt(receipt, action.id, precondition))
                    return fail(error, "persisted mode worker receipt is malformed or bound to another precondition");
            } else if (receipt.kind == DisplayRecoveryCoordinatorRecordKind::RecoveryReceipt) {
                if (expected.empty() || receipt.payload != expected)
                    return fail(error, "persisted mode recovery receipt does not prove the exact approved plane");
            } else {
                return fail(error, "pending mode write has no worker or observation-based recovery receipt");
            }
            std::vector<uint8_t> first, second;
            if (!observe_mode(reservation, plan, action, hooks, hooks.mode_backend, first, error) ||
                !observe_mode(reservation, plan, action, hooks, hooks.mode_backend, second, error) ||
                first != expected || second != first)
                return fail(error, "mode write is not independently observed at the exact approved plane");
            if (!append_progress(reservation, store, journal,
                    DisplayRecoveryCoordinatorRecordKind::EffectConfirmed, action.id, expected, error)) return false;
            continue;
        }

        std::array<uint8_t, 32> precondition{};
        if (stage == 0) {
            std::vector<uint8_t> before;
            if (!capture_pair(plan, hooks, before, error) ||
                !sha256(before.data(), before.size(), precondition))
                return fail(error, "cannot establish a stable pre-action topology for the approved layout write");
            if (!append_progress(reservation, store, journal,
                    DisplayRecoveryCoordinatorRecordKind::ActionIntent, action.id,
                    make_intent(action.id, precondition), error)) return false;
        } else if (!read_intent(journal.records[action_index * 3], action.id, precondition)) {
            return fail(error, "pending layout intent has no valid exact pre-action topology digest; preserve the plan");
        }

        if (journal.records.size() == action_index * 3 + 1) {
            std::vector<uint8_t> current;
            if (!capture_pair(plan, hooks, current, error)) return false;
            bool target_now = false, before_now = false;
            layout_observation_matches(current, plan.target_layout, precondition, target_now, before_now);
            if (target_now) {
                if (!publish_recovery_receipt(reservation, store, journal, action, plan.target_layout, error)) return false;
                continue;
            }
            if (!before_now)
                return fail(error, "current topology matches neither the durable pre-action state nor the approved target; preserve pending recovery");
            DisplayRecoveryCoordinatorWorkerReceipt worker_receipt;
            const auto launch = hooks.launch_layout_worker ? hooks.launch_layout_worker :
                std::function<bool(const std::vector<uint8_t>&, const std::array<uint8_t, 32>&,
                    const std::array<uint8_t, 32>&, uint32_t, const std::array<uint8_t, 32>&,
                    DisplayRecoveryCoordinatorWorkerReceipt&, std::string*)>(
                        launch_display_recovery_coordinator_layout_worker);
            const bool launched = launch(plan.target_layout, journal.plan_sha256,
                action.target_sha256, action.id, precondition, worker_receipt, error);
            std::vector<uint8_t> after;
            if (!capture_pair(plan, hooks, after, error)) return false;
            bool target_after = false, before_after = false;
            layout_observation_matches(after, plan.target_layout, precondition, target_after, before_after);
            if (!launched || worker_receipt.result == DisplayRecoveryCoordinatorWorkerResult::None) {
                if (target_after) {
                    if (!publish_recovery_receipt(reservation, store, journal, action, plan.target_layout, error)) return false;
                    continue;
                }
                return fail(error, before_after
                    ? "layout worker did not complete; the pre-action state is intact and this intent may be retried"
                    : "layout worker outcome is unknown; preserve the pending action for read-only review");
            }
            if (worker_receipt.precondition_sha256 != precondition || !worker_receipt.process_id ||
                (worker_receipt.process_created.dwLowDateTime == 0 && worker_receipt.process_created.dwHighDateTime == 0) ||
                worker_receipt.exit_code != 0 ||
                (worker_receipt.result != DisplayRecoveryCoordinatorWorkerResult::Submitted &&
                 worker_receipt.result != DisplayRecoveryCoordinatorWorkerResult::AlreadyTarget))
                return fail(error, "layout worker receipt is not bound to the exact intent and process identity");
            const auto receipt_bytes = make_worker_receipt(action.id, worker_receipt);
            if (!append_progress(reservation, store, journal,
                    DisplayRecoveryCoordinatorRecordKind::WorkerReceipt, action.id, receipt_bytes, error)) return false;
            continue;
        }

        const auto& receipt = journal.records[action_index * 3 + 1];
        if (receipt.kind == DisplayRecoveryCoordinatorRecordKind::WorkerReceipt) {
            if (!read_worker_receipt(receipt, action.id, precondition))
                return fail(error, "persisted worker receipt is malformed or bound to a different pre-action state");
        } else if (receipt.kind == DisplayRecoveryCoordinatorRecordKind::RecoveryReceipt) {
            if (receipt.payload != make_evidence(action.kind, plan.target_layout))
                return fail(error, "persisted recovery receipt does not prove the exact approved layout target");
        } else {
            return fail(error, "pending write action has no worker or observation-based recovery receipt");
        }
        std::vector<uint8_t> first, second;
        if (!capture_pair(plan, hooks, first, error) || first != plan.target_layout ||
            !capture_pair(plan, hooks, second, error) || second != first)
            return fail(error, "layout write is not yet independently observed at the exact approved target");
        const auto effect = make_evidence(action.kind, second);
        if (effect.empty() || !append_progress(reservation, store, journal,
                DisplayRecoveryCoordinatorRecordKind::EffectConfirmed, action.id, effect, error)) return false;
    }
}

bool execute_pending_display_recovery_coordinator_plan(
    DisplayRecoveryCoordinatorExecutionResult& result, std::string* error) {
    result = {};
    if (error) error->clear();
    DisplayRecoveryCoordinatorPlan bootstrap;
    std::vector<uint8_t> bootstrap_bytes;
    if (!read_display_recovery_coordinator_plan_bootstrap(bootstrap, bootstrap_bytes, error)) return false;
    DisplayDriverRecoverySelection selection;
    for (const auto& source : bootstrap.sources) {
        auto& selected = source.binding.recovery.identity.kind == DisplayRecoveryKind::Topology
            ? selection.topology_transaction_id : selection.persistent_mode_transaction_id;
        if (!selected.empty()) return fail(error, "CCO1 selects more than one fixed journal for one recovery kind");
        selected = source.binding.recovery.identity.transaction_id;
    }
    auto reservation = DisplayDriverRecoveryReservation::prepare(bootstrap.operation_id, selection, error);
    if (!reservation || !reservation->active()) return false;
    HANDLE store = open_display_recovery_coordinator_store(*reservation, error);
    if (store == INVALID_HANDLE_VALUE) return false;
    DisplayRecoveryCoordinatorJournal journal;
    const bool loaded = load_display_recovery_coordinator_store(*reservation, store, journal, error);
    if (!loaded || journal.canonical_plan_bytes != bootstrap_bytes) {
        CloseHandle(store);
        return fail(error, "pending CCO1 changed during reservation acquisition; review and execute it again");
    }
    const bool executed = execute_display_recovery_coordinator_plan(*reservation, store, result, error);
    CloseHandle(store);
    return executed;
}

} // namespace chast
