#include "win/display_recovery_coordinator_execute.h"
#include "win/display_recovery_coordinator_planner.h"
#include "win/display_uninstall_topology.h"
#include "chast/machine_state_security.h"
#include <bcrypt.h>
#include <limits>
#include <type_traits>

namespace {
std::array<uint8_t, 32> recovery_executor_test_digest(const std::vector<uint8_t>& bytes) {
    std::array<uint8_t, 32> digest{};
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD object_bytes = 0, returned = 0;
    std::vector<uint8_t> object;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
        BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&object_bytes),
            sizeof(object_bytes), &returned, 0) >= 0 && returned == sizeof(object_bytes) && object_bytes) {
        object.resize(object_bytes);
        if (BCryptCreateHash(algorithm, &hash, object.data(), object_bytes, nullptr, 0, 0) >= 0 &&
            BCryptHashData(hash, const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()), 0) >= 0)
            BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
    }
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    return digest;
}

std::vector<uint8_t> recovery_executor_test_mode_bytes(
    const chast::PersistentModeSemanticValue& value) {
    std::vector<uint8_t> bytes;
    const std::array<uint32_t, 10> fields{value.fields, value.width, value.height, value.refresh_hz,
             value.bits_per_pixel, static_cast<uint32_t>(value.position_x),
             static_cast<uint32_t>(value.position_y), value.orientation,
        value.display_flags, value.fixed_output};
    for (const uint32_t field : fields)
        for (unsigned i = 0; i != 4; ++i)
            bytes.push_back(static_cast<uint8_t>(field >> (i * 8)));
    return bytes;
}

struct RecoveryModeCrashState {
    uint32_t magic = 0x314d4352; // RCM1 test-only file backend state.
    DEVMODEW runtime{};
    DEVMODEW saved{};
    uint32_t runtime_writes = 0;
    uint32_t saved_writes = 0;
};
static_assert(std::is_trivially_copyable_v<RecoveryModeCrashState>);

struct RecoveryModeCrashRequest {
    uint32_t magic = 0x31514352; // RCQ1 test-only worker request.
    uint32_t plane = UINT32_MAX;
    chast::PersistentModeSemanticValue precondition;
    chast::PersistentModeSemanticValue target;
};
static_assert(std::is_trivially_copyable_v<RecoveryModeCrashRequest>);

std::wstring recovery_mode_crash_state_path() {
    wchar_t path[32768]{};
    const DWORD size = GetEnvironmentVariableW(L"CHAST_RECOVERY_COORDINATOR_MODE_STATE", path,
        static_cast<DWORD>(std::size(path)));
    return size && size < std::size(path) ? std::wstring(path, size) : std::wstring();
}

bool recovery_mode_crash_read(const std::wstring& path, RecoveryModeCrashState& state) {
    state = {};
    Handle file;
    file.value = path.empty() ? INVALID_HANDLE_VALUE : CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    LARGE_INTEGER size{};
    DWORD read = 0;
    return file.value != INVALID_HANDLE_VALUE && GetFileSizeEx(file.value, &size) &&
        size.QuadPart == sizeof(state) && ReadFile(file.value, &state, sizeof(state), &read, nullptr) &&
        read == sizeof(state) && state.magic == 0x314d4352;
}

bool recovery_mode_crash_write(const std::wstring& path, const RecoveryModeCrashState& state) {
    Handle file;
    file.value = path.empty() ? INVALID_HANDLE_VALUE : CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
        0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT |
            FILE_FLAG_WRITE_THROUGH, nullptr);
    DWORD written = 0;
    return file.value != INVALID_HANDLE_VALUE && WriteFile(file.value, &state, sizeof(state), &written, nullptr) &&
        written == sizeof(state) && SetEndOfFile(file.value) && FlushFileBuffers(file.value);
}

class RecoveryModeCrashBackend final : public chast::PersistentDisplayModeBackend {
public:
    bool identity(const std::wstring&, chast::PersistentModeIdentity& identity, std::string*) override {
        identity.monitor = L"\\\\?\\display#virtual";
        identity.adapter = {10, 0};
        return true;
    }
    bool query(const std::wstring&, DWORD index, DEVMODEW& mode, std::string* error) override {
        RecoveryModeCrashState state;
        if (!recovery_mode_crash_read(recovery_mode_crash_state_path(), state)) {
            if (error) *error = "cannot read the isolated mode crash state";
            return false;
        }
        if (index == ENUM_CURRENT_SETTINGS) mode = state.runtime;
        else if (index == ENUM_REGISTRY_SETTINGS) mode = state.saved;
        else {
            if (error) *error = "unexpected mode index in the isolated crash worker";
            return false;
        }
        return true;
    }
    LONG change(const std::wstring&, const DEVMODEW& request, DWORD flags) override {
        RecoveryModeCrashState state;
        if (!recovery_mode_crash_read(recovery_mode_crash_state_path(), state) ||
            request.dmFields != (DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL))
            return DISP_CHANGE_FAILED;
        const bool saved = (flags & CDS_UPDATEREGISTRY) != 0;
        if (flags != (saved ? DWORD(CDS_UPDATEREGISTRY | CDS_NORESET) : DWORD(0)))
            return DISP_CHANGE_BADFLAGS;
        auto& mode = saved ? state.saved : state.runtime;
        mode.dmPelsWidth = request.dmPelsWidth;
        mode.dmPelsHeight = request.dmPelsHeight;
        mode.dmDisplayFrequency = request.dmDisplayFrequency;
        mode.dmBitsPerPel = request.dmBitsPerPel;
        if (saved) ++state.saved_writes;
        else ++state.runtime_writes;
        return recovery_mode_crash_write(recovery_mode_crash_state_path(), state)
            ? DISP_CHANGE_SUCCESSFUL : DISP_CHANGE_FAILED;
    }
};

struct ScopedRecoveryEnvironment {
    std::wstring name;
    std::wstring previous;
    bool existed = false;
    bool updated = false;
    ScopedRecoveryEnvironment(const wchar_t* variable, const std::wstring& value) : name(variable) {
        wchar_t buffer[32768]{};
        const DWORD size = GetEnvironmentVariableW(variable, buffer, static_cast<DWORD>(std::size(buffer)));
        if (size && size < std::size(buffer)) {
            previous.assign(buffer, size);
            existed = true;
        }
        updated = SetEnvironmentVariableW(variable, value.c_str()) != FALSE;
    }
    ~ScopedRecoveryEnvironment() {
        SetEnvironmentVariableW(name.c_str(), existed ? previous.c_str() : nullptr);
    }
};

struct ScopedRecoveryModeCrashFiles {
    std::wstring state_path;
    std::wstring request_path;
    bool create(RecoveryModeCrashState initial, std::string* error) {
        wchar_t directory[MAX_PATH + 1]{};
        const DWORD directory_size = GetTempPathW(static_cast<DWORD>(std::size(directory)), directory);
        wchar_t path[MAX_PATH + 1]{};
        if (!directory_size || directory_size >= std::size(directory) ||
            !GetTempFileNameW(directory, L"rcm", 0, path)) {
            if (error) *error = "cannot allocate an isolated mode crash state file";
            return false;
        }
        state_path = path;
        request_path = state_path + L".request";
        if (!recovery_mode_crash_write(state_path, initial)) {
            if (error) *error = "cannot initialize the isolated mode crash state file";
            return false;
        }
        return true;
    }
    ~ScopedRecoveryModeCrashFiles() {
        if (!request_path.empty()) DeleteFileW(request_path.c_str());
        if (!state_path.empty()) DeleteFileW(state_path.c_str());
    }
};

bool recovery_mode_crash_write_request(const std::wstring& path,
    const RecoveryModeCrashRequest& request, std::string* error) {
    Handle file;
    file.value = path.empty() ? INVALID_HANDLE_VALUE : CreateFileW(path.c_str(), GENERIC_WRITE,
        0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT |
            FILE_FLAG_WRITE_THROUGH, nullptr);
    DWORD written = 0;
    if (file.value == INVALID_HANDLE_VALUE ||
        !WriteFile(file.value, &request, sizeof(request), &written, nullptr) ||
        written != sizeof(request) || !FlushFileBuffers(file.value)) {
        if (error) *error = "cannot persist the isolated mode crash worker request";
        return false;
    }
    return true;
}

std::wstring recovery_coordinator_crash_layout_path() {
    wchar_t path[32768]{};
    const DWORD size = GetEnvironmentVariableW(L"CHAST_RECOVERY_COORDINATOR_CRASH_LAYOUT", path,
        static_cast<DWORD>(std::size(path)));
    return size && size < std::size(path) ? std::wstring(path, size) : std::wstring();
}

int display_recovery_coordinator_mode_crash_worker(int argc, wchar_t** argv) {
    if (argc != 3 || std::wstring(argv[1]) != L"--recovery-coordinator-mode-crash-worker") return 2;
    Mapping mapping(map_name(), false);
    Handle request_file;
    request_file.value = CreateFileW(argv[2], GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    RecoveryModeCrashRequest request{};
    DWORD read = 0;
    if (request_file.value == INVALID_HANDLE_VALUE ||
        !ReadFile(request_file.value, &request, sizeof(request), &read, nullptr) ||
        read != sizeof(request) || request.magic != 0x31514352 || request.plane > 1) return 3;
    chast::PersistentDisplayModeSemantics semantics;
    semantics.device = L"memory-display";
    semantics.monitor = L"\\\\?\\display#virtual";
    semantics.adapter = {10, 0};
    chast::PersistentModePlaneWriteResult result = chast::PersistentModePlaneWriteResult::Failed;
    LONG status = DISP_CHANGE_FAILED;
    std::string error;
    if (!chast::conditionally_write_persistent_display_mode_plane(semantics, request.plane,
            request.precondition, request.target, result, &status, &error,
            std::make_shared<RecoveryModeCrashBackend>()) ||
        result != chast::PersistentModePlaneWriteResult::Submitted || status != DISP_CHANGE_SUCCESSFUL)
        return 4;
    InterlockedExchange(&state->checkpoint, 73);
    Sleep(INFINITE); // Parent kills this child after observing the applied state, before any receipt exists.
    return 92;
}

bool recovery_coordinator_crash_read_layout(std::vector<uint8_t>& bytes, std::string* error) {
    bytes.clear();
    const auto path = recovery_coordinator_crash_layout_path();
    Handle file;
    file.value = path.empty() ? INVALID_HANDLE_VALUE : CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    LARGE_INTEGER size{};
    if (file.value == INVALID_HANDLE_VALUE || !GetFileSizeEx(file.value, &size) ||
        size.QuadPart <= 0 || size.QuadPart > 1024 * 1024) {
        if (error) *error = "cannot open the bounded synthetic current-layout fixture";
        return false;
    }
    bytes.resize(static_cast<size_t>(size.QuadPart));
    size_t offset = 0;
    while (offset < bytes.size()) {
        DWORD read = 0;
        const DWORD request = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset, 64 * 1024));
        if (!ReadFile(file.value, bytes.data() + offset, request, &read, nullptr) || !read || read > request) {
            bytes.clear();
            if (error) *error = "cannot read the complete synthetic current-layout fixture";
            return false;
        }
        offset += read;
    }
    return true;
}

bool recovery_coordinator_crash_write_layout(const std::vector<uint8_t>& bytes, std::string* error) {
    const auto path = recovery_coordinator_crash_layout_path();
    Handle file;
    file.value = path.empty() ? INVALID_HANDLE_VALUE : CreateFileW(path.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file.value == INVALID_HANDLE_VALUE || bytes.empty() || bytes.size() > 1024 * 1024) {
        if (error) *error = "cannot create the bounded synthetic current-layout fixture";
        return false;
    }
    size_t offset = 0;
    while (offset < bytes.size()) {
        DWORD written = 0;
        const DWORD request = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset, 64 * 1024));
        if (!WriteFile(file.value, bytes.data() + offset, request, &written, nullptr) || !written || written > request) {
            if (error) *error = "cannot write the complete synthetic current-layout fixture";
            return false;
        }
        offset += written;
    }
    if (!FlushFileBuffers(file.value)) {
        if (error) *error = "cannot flush the synthetic current-layout fixture";
        return false;
    }
    return true;
}
}

void display_recovery_coordinator_mode_helper_crash_test() {
    using Disposition = chast::DisplayRecoveryCoordinatorDisposition;
    using Kind = chast::DisplayRecoveryCoordinatorActionKind;
    using RecordKind = chast::DisplayRecoveryCoordinatorRecordKind;

    const auto map = L"chast-recovery-mode-helper-crash-" + std::to_wstring(GetCurrentProcessId());
    ScopedRecoveryEnvironment map_environment(L"CHAST_INSTALLER_TEST_MAP", map);
    require(map_environment.updated, "publish a private checkpoint mapping name for the mode helper child");
    Mapping shared(map, true);
    InterlockedExchange(&state->checkpoint, 0);

    RecoveryModeCrashState initial{};
    initial.runtime = reservation_mode_fixture_mode(2560, 1440, 0);
    initial.saved = reservation_mode_fixture_mode(1280, 720, -1600);
    ScopedRecoveryModeCrashFiles crash_files;
    std::string error;
    require(crash_files.create(initial, &error), "create the isolated persistent-mode state for helper crash injection");
    ScopedRecoveryEnvironment state_environment(L"CHAST_RECOVERY_COORDINATOR_MODE_STATE", crash_files.state_path);
    require(state_environment.updated, "publish the isolated file-backend state path to the helper process");

    CompensationBindingFixture fixture(4418);
    bind_both_recovery_dependencies(fixture);
    auto& source = fixture.prepared.source;
    const auto target_layout = source.baseline.topology;
    release_binding_fixture_handles(fixture);
    chast::DisplayDriverRecoverySelection selection{
        fixture.topology_reference.identity.transaction_id,
        fixture.mode_reference.identity.transaction_id};
    auto reservation = chast::DisplayDriverRecoveryReservation::prepare(
        source.operation, selection, &source.error);
    require(reservation != nullptr, "reserve the exact topology and mode sources for helper-crash adoption");
    if (!reservation) return;

    chast::DisplayUninstallTopology changed;
    std::vector<uint8_t> before;
    require(chast::decode_display_uninstall_topology(target_layout, changed, &error) &&
        !changed.layout.paths.empty(), "decode the approved topology for helper-crash execution");
    const auto expected_desktop = changed.desktop;
    const auto mode_index = changed.layout.paths.back().sourceInfo.modeInfoIdx;
    require(mode_index < changed.layout.modes.size(), "helper-crash topology retains a complete source mode");
    changed.layout.modes[mode_index].sourceMode.position.x += 24;
    require(chast::encode_display_uninstall_topology(changed, before, &error),
        "construct a distinct synthetic layout precondition without changing the desktop");
    auto current = before;

    auto backend = std::make_shared<RecoveryModeCrashBackend>();
    chast::DisplayRecoveryCoordinatorPlanRequest request;
    request.target_layout = target_layout;
    request.sources.push_back({chast::DisplayRecoveryKind::Topology,
        fixture.topology_reference.identity.transaction_id, Disposition::RestoreToSelectedTarget});
    request.sources.push_back({chast::DisplayRecoveryKind::PersistentMode,
        fixture.mode_reference.identity.transaction_id, Disposition::RestoreToSelectedTarget});
    request.mode_targets.push_back({fixture.mode_reference.identity.transaction_id, 0,
        planner_mode_value(1920, 1080, 0)});
    request.mode_targets.push_back({fixture.mode_reference.identity.transaction_id, 1,
        planner_mode_value(1600, 900, -1600)});

    chast::DisplayRecoveryCoordinatorExecutionHooks hooks;
    hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) {
        bytes = current;
        return true;
    };
    hooks.current_desktop_context = [&](chast::DisplayUninstallDesktopContext& context, std::string*) {
        context = expected_desktop;
        return true;
    };
    hooks.desktop_ready = [](const auto&, std::string*) { return true; };
    hooks.mode_backend = backend;
    chast::DisplayDriverRecoveryObservationHooks observation_hooks;
    observation_hooks.current_topology = hooks.current_topology;
    observation_hooks.desktop_ready = hooks.desktop_ready;
    chast::DisplayRecoveryCoordinatorPlan plan;
    require(chast::build_display_recovery_coordinator_plan(*reservation, request, plan, &error,
            backend, observation_hooks) && plan.actions.size() == 6 &&
        plan.actions[0].kind == Kind::RestoreLayout &&
        plan.actions[1].kind == Kind::RestoreSavedMode &&
        plan.actions[2].kind == Kind::VerifySavedMode &&
        plan.actions[3].kind == Kind::RestoreRuntimeMode &&
        plan.actions[4].kind == Kind::VerifyRuntimeMode &&
        plan.actions[5].kind == Kind::VerifyLayout,
        "build the approved layout, saved-mode, runtime-mode recovery order");

    std::vector<uint8_t> plan_bytes;
    require(chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
        "encode the exact approved mode helper crash plan");
    Handle store;
    store.value = chast::create_display_recovery_coordinator_store(*reservation, plan_bytes, &error);
    require(store.value != INVALID_HANDLE_VALUE, "publish the isolated mode helper crash plan");
    if (store.value == INVALID_HANDLE_VALUE) return;
    chast::DisplayRecoveryCoordinatorReview review;
    chast::DisplayRecoveryCoordinatorApproval approval;
    require(chast::review_display_recovery_coordinator_plan(*reservation, store.value, review, &error) &&
        chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
            review.canonical_plan_sha256_hex, approval, &error),
        "approve only the exact mode helper crash plan before writing either mode plane");

    hooks.launch_layout_worker = [&](const std::vector<uint8_t>& approved_target,
        const std::array<uint8_t, 32>&, const std::array<uint8_t, 32>&, uint32_t action_id,
        const std::array<uint8_t, 32>& precondition,
        chast::DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string*) {
        require(action_id == 1 && approved_target == target_layout &&
            precondition == recovery_executor_test_digest(before),
            "layout action receives the exact approved target and durable precondition");
        current = target_layout;
        receipt.process_id = 12418;
        receipt.process_created = {218, 456};
        receipt.exit_code = 0;
        receipt.result = chast::DisplayRecoveryCoordinatorWorkerResult::Submitted;
        receipt.precondition_sha256 = precondition;
        return true;
    };
    unsigned mode_launches = 0;
    hooks.launch_mode_worker = [&](const chast::DisplayRecoveryCoordinatorModeWorkerRequest& mode_request,
        chast::DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string* detail) {
        ++mode_launches;
        const bool saved = mode_request.plane == 1;
        const uint32_t expected_action = saved ? 2u : 4u;
        const auto expected_before = saved ? planner_mode_value(1280, 720, -1600)
                                           : planner_mode_value(2560, 1440, 0);
        const auto expected_target = saved ? planner_mode_value(1600, 900, -1600)
                                           : planner_mode_value(1920, 1080, 0);
        require(mode_request.action_id == expected_action && mode_request.plane < 2 &&
            mode_request.desktop_context == expected_desktop &&
            mode_request.precondition == expected_before && mode_request.target == expected_target,
            "mode helper request is bound to the ordered plane and exact approved precondition/target");

        if (saved) {
            chast::PersistentModePlaneWriteResult result = chast::PersistentModePlaneWriteResult::Failed;
            LONG status = DISP_CHANGE_FAILED;
            if (!chast::conditionally_write_persistent_display_mode_plane(mode_request.semantics,
                    mode_request.plane, mode_request.precondition, mode_request.target,
                    result, &status, detail, backend) ||
                result != chast::PersistentModePlaneWriteResult::Submitted || status != DISP_CHANGE_SUCCESSFUL)
                return false;
            receipt.process_id = 12419;
            receipt.process_created = {219, 456};
            receipt.exit_code = 0;
            receipt.result = chast::DisplayRecoveryCoordinatorWorkerResult::Submitted;
            receipt.precondition_sha256 = mode_request.precondition_sha256;
            return true;
        }

        RecoveryModeCrashRequest worker_request{};
        worker_request.plane = mode_request.plane;
        worker_request.precondition = mode_request.precondition;
        worker_request.target = mode_request.target;
        if (!recovery_mode_crash_write_request(crash_files.request_path, worker_request, detail)) return false;

        InterlockedExchange(&state->checkpoint, 0);
        const std::wstring image = executable();
        std::wstring command = L"\"" + image + L"\" --recovery-coordinator-mode-crash-worker \"" +
            crash_files.request_path + L"\"";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        if (!CreateProcessW(image.c_str(), command.data(), nullptr, nullptr, FALSE,
                CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child)) {
            if (detail) *detail = "cannot launch the isolated persistent-mode crash worker";
            return false;
        }
        struct ChildGuard {
            HANDLE process = nullptr;
            HANDLE thread = nullptr;
            ~ChildGuard() {
                if (thread) CloseHandle(thread);
                if (process) {
                    if (WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
                        TerminateProcess(process, 99);
                        WaitForSingleObject(process, 5000);
                    }
                    CloseHandle(process);
                }
            }
        } guard{child.hProcess, child.hThread};

        const bool reached_checkpoint = until([&] {
            return InterlockedCompareExchange(&state->checkpoint, 0, 0) == 73;
        }, 10000);
        RecoveryModeCrashState applied{};
        if (!reached_checkpoint || !recovery_mode_crash_read(crash_files.state_path, applied) ||
            applied.runtime.dmPelsWidth != expected_target.width ||
            applied.runtime.dmPelsHeight != expected_target.height ||
            applied.runtime.dmDisplayFrequency != expected_target.refresh_hz ||
            applied.runtime.dmBitsPerPel != expected_target.bits_per_pixel ||
            applied.runtime.dmPosition.x != expected_target.position_x ||
            applied.runtime.dmPosition.y != expected_target.position_y || applied.runtime_writes != 1 ||
            applied.saved_writes != 1) {
            if (detail) *detail = "mode crash worker did not durably apply the exact runtime target";
            return false;
        }
        require(TerminateProcess(child.hProcess, 99) != FALSE &&
            WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0,
            "terminate and drain the helper after its mode write but before it can return a receipt");
        guard.process = nullptr;
        CloseHandle(child.hProcess);
        if (detail) *detail = "mode helper was terminated after the exact target write and before its receipt";
        return false;
    };

    chast::DisplayRecoveryCoordinatorExecutionResult result;
    chast::DisplayRecoveryCoordinatorJournal journal;
    require(chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
            result, &error, hooks) && result.complete && result.completed_actions == 6 &&
        result.sources_remain_pending && mode_launches == 2,
        "adopt the exact runtime target after the helper dies and finish all independent confirmations");
    RecoveryModeCrashState final_state{};
    require(recovery_mode_crash_read(crash_files.state_path, final_state) &&
        final_state.runtime.dmPelsWidth == 1920 && final_state.runtime.dmPelsHeight == 1080 &&
        final_state.runtime.dmDisplayFrequency == 60 && final_state.runtime.dmBitsPerPel == 32 &&
        final_state.saved.dmPelsWidth == 1600 && final_state.saved.dmPelsHeight == 900 &&
        final_state.saved.dmDisplayFrequency == 60 && final_state.saved.dmBitsPerPel == 32 &&
        final_state.saved.dmPosition.x == -1600 && final_state.runtime_writes == 1 &&
        final_state.saved_writes == 1,
        "verify both exact mode targets and prove the killed helper did not cause a duplicate write");
    require(chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
        journal.records.size() == plan.actions.size() * 3 &&
        journal.records[4].kind == RecordKind::WorkerReceipt &&
        journal.records[10].kind == RecordKind::RecoveryReceipt &&
        journal.records[11].kind == RecordKind::EffectConfirmed,
        "persist observation-based adoption separately from the killed helper receipt and effect confirmation");
    CloseHandle(store.value);
    store.value = INVALID_HANDLE_VALUE;
    require(DeleteFileW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != FALSE &&
        DeleteFileW(chast::display_driver_recovery_coordinator_approval_path().c_str()) != FALSE,
        "remove only the isolated pending plan and approval created by the crash test");
    std::printf("persistent-mode helper crash was adopted from the exact durable target without replay\n");
}

void display_recovery_coordinator_execute_tests() {
    using Disposition = chast::DisplayRecoveryCoordinatorDisposition;
    using Kind = chast::DisplayRecoveryCoordinatorActionKind;

    {
        CompensationBindingFixture fixture(4409);
        auto plan = coordinator_fixture_plan(fixture);
        auto& source = fixture.prepared.source;
        std::string error;
        std::vector<uint8_t> plan_bytes;
        require(chast::seal_display_recovery_coordinator_plan(plan, &error) &&
            chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
            "prepare a valid approved plan containing unsupported mode writes");
        chast::DisplayDriverRecoverySelection selection{
            fixture.topology_reference.identity.transaction_id,
            fixture.mode_reference.identity.transaction_id};
        release_binding_fixture_handles(fixture);
        auto reservation = chast::DisplayDriverRecoveryReservation::prepare(
            source.operation, selection, &source.error);
        require(reservation != nullptr, "reserve every dependency named by the mixed-action plan");
        if (reservation) {
            Handle store;
            store.value = chast::create_display_recovery_coordinator_store(
                *reservation, plan_bytes, &error);
            require(store.value != INVALID_HANDLE_VALUE, "publish the unsupported-action plan in isolation");
            if (store.value != INVALID_HANDLE_VALUE) {
                chast::DisplayRecoveryCoordinatorReview review;
                chast::DisplayRecoveryCoordinatorApproval approval;
                require(chast::review_display_recovery_coordinator_plan(
                        *reservation, store.value, review, &error) &&
                    chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
                        review.canonical_plan_sha256_hex, approval, &error),
                    "approve the exact unsupported-action plan before testing executor preflight");
                unsigned topology_reads = 0;
                chast::DisplayRecoveryCoordinatorExecutionHooks hooks;
                hooks.current_topology = [&](std::vector<uint8_t>&, std::string*) {
                    ++topology_reads;
                    return false;
                };
                chast::DisplayRecoveryCoordinatorExecutionResult result;
                chast::DisplayRecoveryCoordinatorJournal journal;
                require(!chast::execute_display_recovery_coordinator_plan(
                        *reservation, store.value, result, &error, hooks) &&
                    topology_reads == 0 && result.completed_actions == 0 &&
                    chast::load_display_recovery_coordinator_store(
                        *reservation, store.value, journal, &error) && journal.records.empty(),
                    "reject unsupported mode/PnP actions before observation, progress or device access");
                CloseHandle(store.value);
                store.value = INVALID_HANDLE_VALUE;
                require(DeleteFileW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != FALSE &&
                    DeleteFileW(chast::display_driver_recovery_coordinator_approval_path().c_str()) != FALSE,
                    "clean up only the isolated unsupported-action plan");
            }
        }
    }

    const auto run_layout_case = [&](unsigned fixture_id, bool lose_receipt_after_write,
        bool real_helper_rejects_before_submit = false) {
        CompensationBindingFixture fixture(fixture_id);
        bind_both_recovery_dependencies(fixture);
        auto& source = fixture.prepared.source;
        const auto target = source.baseline.topology;
        release_binding_fixture_handles(fixture);
        require(DeleteFileW(chast::display_persistent_mode_store_path().c_str()) != FALSE &&
            DeleteFileW(fixture.mode_binding_path.c_str()) != FALSE,
            "remove the unselected mode dependency so the topology-only plan has an exact reservation set");
        chast::DisplayDriverRecoverySelection selection;
        selection.topology_transaction_id = fixture.topology_reference.identity.transaction_id;
        auto reservation = chast::DisplayDriverRecoveryReservation::prepare(
            source.operation, selection, &source.error);
        if (!reservation) std::printf("layout executor reservation failed: %s\n", source.error.c_str());
        require(reservation != nullptr,
            "reserve the exact topology transaction for isolated layout-action execution");
        if (!reservation) return;

        chast::DisplayUninstallTopology changed;
        std::string error;
        std::vector<uint8_t> before;
        require(chast::decode_display_uninstall_topology(target, changed, &error) &&
            !changed.layout.paths.empty(), "decode the recorded baseline for the write-action fixture");
        auto& last_path = changed.layout.paths.back();
        require(last_path.sourceInfo.modeInfoIdx < changed.layout.modes.size(),
            "fixture topology has a complete source mode");
        changed.layout.modes[last_path.sourceInfo.modeInfoIdx].sourceMode.position.x += 24;
        require(chast::encode_display_uninstall_topology(changed, before, &error),
            "construct a different but complete current topology without touching the desktop");
        auto current = before;

        chast::DisplayRecoveryCoordinatorPlanRequest request;
        request.target_layout = target;
        request.sources.push_back({chast::DisplayRecoveryKind::Topology,
            fixture.topology_reference.identity.transaction_id,
            Disposition::RestoreToSelectedTarget});
        chast::DisplayRecoveryCoordinatorPlan plan;
        chast::DisplayRecoveryCoordinatorExecutionHooks hooks;
        hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) {
            bytes = current;
            return true;
        };
        hooks.desktop_ready = [](const auto&, std::string*) { return true; };
        require(chast::build_display_recovery_coordinator_plan(*reservation, request,
                plan, &error, {}, [&] {
                    chast::DisplayDriverRecoveryObservationHooks observations;
                    observations.current_topology = hooks.current_topology;
                    observations.desktop_ready = hooks.desktop_ready;
                    return observations;
                }()) &&
            plan.actions.size() == 2 && plan.actions.front().kind == Kind::RestoreLayout &&
            plan.actions.back().kind == Kind::VerifyLayout,
            "build a topology-only plan with one conditional write and a final exact-layout check");

        std::vector<uint8_t> plan_bytes;
        require(chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
            "encode the exact approved two-action layout plan");
        Handle store;
        store.value = chast::create_display_recovery_coordinator_store(*reservation, plan_bytes, &error);
        require(store.value != INVALID_HANDLE_VALUE, "publish the isolated pending layout plan");
        if (store.value == INVALID_HANDLE_VALUE) return;
        chast::DisplayRecoveryCoordinatorReview review;
        chast::DisplayRecoveryCoordinatorApproval approval;
        require(chast::review_display_recovery_coordinator_plan(*reservation, store.value, review, &error) &&
            chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
                review.canonical_plan_sha256_hex, approval, &error),
            "approve only the exact plan bytes before the executor can append progress");

        unsigned launches = 0;
        hooks.launch_layout_worker = [&](const std::vector<uint8_t>& approved_target,
            const std::array<uint8_t, 32>&, const std::array<uint8_t, 32>&, uint32_t action_id,
            const std::array<uint8_t, 32>&,
            chast::DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string* detail) {
            ++launches;
            require(action_id == 1 && approved_target == target,
                "worker capability names the exact first action and approved target");
            if (real_helper_rejects_before_submit) {
                std::array<uint8_t, 32> plan_digest{}, action_digest{}, wrong_precondition{};
                action_digest.fill(0x62);
                wrong_precondition.fill(0xa5);
                std::vector<uint8_t> real_before, real_after;
                const bool captured_before = chast::capture_display_uninstall_topology(real_before, detail);
                const bool helper_completed = chast::launch_display_recovery_coordinator_layout_worker(
                    approved_target, plan_digest, action_digest, action_id, wrong_precondition, receipt, detail);
                const std::string helper_error = detail ? *detail : std::string();
                const bool captured_after = chast::capture_display_uninstall_topology(real_after, detail);
                require(captured_before && !helper_completed && captured_after && real_before == real_after &&
                    receipt.process_id != 0 &&
                    (receipt.process_created.dwLowDateTime != 0 || receipt.process_created.dwHighDateTime != 0) &&
                    receipt.result == chast::DisplayRecoveryCoordinatorWorkerResult::Rejected &&
                    receipt.exit_code == 6 && receipt.system_error == ERROR_INVALID_DATA,
                    "real supervised helper rejects an invalid capability before display access or submission");
                if (detail) *detail = helper_error;
                return false;
            }
            if (lose_receipt_after_write) {
                current = target;
                if (detail) *detail = "simulated coordinator loss after the device effect";
                return false;
            }
            current = target;
            receipt.process_id = 12345;
            receipt.process_created = {123, 456};
            receipt.exit_code = 0;
            receipt.result = chast::DisplayRecoveryCoordinatorWorkerResult::Submitted;
            receipt.precondition_sha256 = recovery_executor_test_digest(before);
            return true;
        };

        chast::DisplayRecoveryCoordinatorExecutionResult result;
        if (real_helper_rejects_before_submit) {
            require(!chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks),
                "keep the approved action pending when the real helper exits before submission");
        }
        if (lose_receipt_after_write) {
            require(chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks) && result.complete && result.completed_actions == 2,
                "adopt an exact target observed after helper exit even when its process receipt was lost");
        } else {
            if (!real_helper_rejects_before_submit) {
                hooks.launch_layout_worker = [&](const std::vector<uint8_t>&,
                    const std::array<uint8_t, 32>&, const std::array<uint8_t, 32>&, uint32_t,
                    const std::array<uint8_t, 32>&,
                    chast::DisplayRecoveryCoordinatorWorkerReceipt&, std::string* detail) {
                    ++launches;
                    if (detail) *detail = "simulated helper never started";
                    return false;
                };
                require(!chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                        result, &error, hooks),
                    "leave an intent retryable when helper preparation fails without changing the desktop");
            }
            chast::DisplayRecoveryCoordinatorJournal journal;
            require(chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
                journal.records.size() == 1 && journal.records[0].kind ==
                    chast::DisplayRecoveryCoordinatorRecordKind::ActionIntent,
                real_helper_rejects_before_submit
                    ? "persist only the precondition-bound intent after the real helper rejects before submission"
                    : "persist only the precondition-bound intent when the helper never starts");

            // A third state is ambiguous and must never trigger a blind replay.
            auto external = changed;
            external.layout.modes[external.layout.paths.back().sourceInfo.modeInfoIdx].sourceMode.position.x += 24;
            require(chast::encode_display_uninstall_topology(external, current, &error),
                "create an unrelated intervening layout for the recovery refusal case");
            const unsigned before_refusal = launches;
            require(!chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks) && launches == before_refusal &&
                chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
                journal.records.size() == 1,
                "refuse to relaunch while the desktop matches neither the durable precondition nor target");

            current = before;
            hooks.launch_layout_worker = [&](const std::vector<uint8_t>& approved_target,
                const std::array<uint8_t, 32>&, const std::array<uint8_t, 32>&, uint32_t action_id,
                const std::array<uint8_t, 32>&,
                chast::DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string*) {
                ++launches;
                require(action_id == 1 && approved_target == target,
                    "resumed worker remains bound to the original action and target");
                current = target;
                receipt.process_id = 12346;
                receipt.process_created = {124, 456};
                receipt.exit_code = 0;
                receipt.result = chast::DisplayRecoveryCoordinatorWorkerResult::Submitted;
                receipt.precondition_sha256 = recovery_executor_test_digest(before);
                return true;
            };
            require(chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks) && result.complete && result.completed_actions == 2,
                "resume the same intent and complete only after independent target confirmation");
            require(chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
                journal.records.size() == plan.actions.size() * 3 &&
                journal.records[1].kind == chast::DisplayRecoveryCoordinatorRecordKind::WorkerReceipt &&
                journal.records[2].kind == chast::DisplayRecoveryCoordinatorRecordKind::EffectConfirmed,
                "persist worker process identity before separate effect confirmation");
        }

        if (lose_receipt_after_write) {
            chast::DisplayRecoveryCoordinatorJournal journal;
            require(chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
                journal.records[1].kind == chast::DisplayRecoveryCoordinatorRecordKind::RecoveryReceipt &&
                journal.records[2].kind == chast::DisplayRecoveryCoordinatorRecordKind::EffectConfirmed,
                "record crash adoption separately from a supervised worker receipt");
        }
        require(result.sources_remain_pending,
            "coordinator execution never retires source journals or clears the pending gate");
        CloseHandle(store.value);
        store.value = INVALID_HANDLE_VALUE;
        require(DeleteFileW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != FALSE &&
            DeleteFileW(chast::display_driver_recovery_coordinator_approval_path().c_str()) != FALSE,
            "clean up only the isolated coordinator fixture files");
    };

    run_layout_case(4410, false);
    run_layout_case(4411, true);
    if (chast::process_is_elevated_administrator()) run_layout_case(4413, false, true);

    const auto run_mode_write_case = [&](unsigned fixture_id, bool lose_worker_receipt,
        bool ambiguous_retry_case = false, bool desktop_context_change = false) {
        CompensationBindingFixture fixture(fixture_id);
        bind_both_recovery_dependencies(fixture);
        auto& source = fixture.prepared.source;
        const auto target_layout = source.baseline.topology;
        release_binding_fixture_handles(fixture);
        chast::DisplayDriverRecoverySelection selection{
            fixture.topology_reference.identity.transaction_id,
            fixture.mode_reference.identity.transaction_id};
        auto reservation = chast::DisplayDriverRecoveryReservation::prepare(
            source.operation, selection, &source.error);
        require(reservation != nullptr, "reserve exact topology and CPM1 mode sources for approved plane writes");
        if (!reservation) return;

        chast::DisplayUninstallTopology changed;
        std::vector<uint8_t> before;
        std::string error;
        require(chast::decode_display_uninstall_topology(target_layout, changed, &error) &&
            !changed.layout.paths.empty(), "decode the approved layout for mode-write ordering");
        const auto expected_desktop = changed.desktop;
        auto live_desktop = expected_desktop;
        const auto source_mode = changed.layout.paths.back().sourceInfo.modeInfoIdx;
        require(source_mode < changed.layout.modes.size(), "approved mode-write layout retains its source mode");
        changed.layout.modes[source_mode].sourceMode.position.x += 24;
        require(chast::encode_display_uninstall_topology(changed, before, &error),
            "prepare a synthetic pre-restore layout without touching the active desktop");
        auto current = before;

        auto backend_state = std::make_shared<ReservationModeBackendState>();
        backend_state->runtime = reservation_mode_fixture_mode(2560, 1440, 0);
        backend_state->saved = reservation_mode_fixture_mode(1280, 720, -1600);
        auto backend = std::make_shared<ReservationModeBackend>(backend_state);
        chast::DisplayRecoveryCoordinatorPlanRequest request;
        request.target_layout = target_layout;
        request.sources.push_back({chast::DisplayRecoveryKind::Topology,
            fixture.topology_reference.identity.transaction_id, Disposition::RestoreToSelectedTarget});
        request.sources.push_back({chast::DisplayRecoveryKind::PersistentMode,
            fixture.mode_reference.identity.transaction_id, Disposition::RestoreToSelectedTarget});
        request.mode_targets.push_back({fixture.mode_reference.identity.transaction_id, 0,
            planner_mode_value(1920, 1080, 0)});
        request.mode_targets.push_back({fixture.mode_reference.identity.transaction_id, 1,
            planner_mode_value(1600, 900, -1600)});
        chast::DisplayRecoveryCoordinatorExecutionHooks hooks;
        hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) {
            bytes = current;
            return true;
        };
        hooks.current_desktop_context = [&](chast::DisplayUninstallDesktopContext& context, std::string*) {
            context = live_desktop;
            return true;
        };
        hooks.desktop_ready = [](const auto&, std::string*) { return true; };
        hooks.mode_backend = backend;
        chast::DisplayRecoveryCoordinatorPlan plan;
        chast::DisplayDriverRecoveryObservationHooks observation_hooks;
        observation_hooks.current_topology = hooks.current_topology;
        observation_hooks.desktop_ready = hooks.desktop_ready;
        require(chast::build_display_recovery_coordinator_plan(*reservation, request,
                plan, &error, backend, observation_hooks) && plan.actions.size() == 6 &&
            plan.actions[0].kind == Kind::RestoreLayout &&
            plan.actions[1].kind == Kind::RestoreSavedMode &&
            plan.actions[2].kind == Kind::VerifySavedMode &&
            plan.actions[3].kind == Kind::RestoreRuntimeMode &&
            plan.actions[4].kind == Kind::VerifyRuntimeMode &&
            plan.actions[5].kind == Kind::VerifyLayout,
            "restore and verify the saved profile before restoring and verifying the runtime mode");
        auto reversed_mode_order = plan;
        std::swap(reversed_mode_order.actions[1], reversed_mode_order.actions[3]);
        std::swap(reversed_mode_order.actions[2], reversed_mode_order.actions[4]);
        for (size_t i = 0; i < reversed_mode_order.actions.size(); ++i) {
            reversed_mode_order.actions[i].id = static_cast<uint32_t>(i + 1);
            reversed_mode_order.actions[i].predecessors = i
                ? std::vector<uint32_t>{static_cast<uint32_t>(i)} : std::vector<uint32_t>{};
        }
        require(!chast::validate_display_recovery_coordinator_plan(reversed_mode_order, &error),
            "reject a serialized plan that restores runtime mode before the saved profile is verified");
        std::vector<uint8_t> plan_bytes;
        require(chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
            "encode both explicit mode targets into the exact approved plan");
        Handle store;
        store.value = chast::create_display_recovery_coordinator_store(*reservation, plan_bytes, &error);
        require(store.value != INVALID_HANDLE_VALUE, "publish the isolated approved mode-write plan");
        if (store.value == INVALID_HANDLE_VALUE) return;
        chast::DisplayRecoveryCoordinatorReview review;
        chast::DisplayRecoveryCoordinatorApproval approval;
        require(chast::review_display_recovery_coordinator_plan(*reservation, store.value, review, &error) &&
            chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
                review.canonical_plan_sha256_hex, approval, &error),
            "approve the exact plan before any runtime or saved mode write");
        chast::DisplayRecoveryCoordinatorJournal approved_journal;
        require(chast::load_display_recovery_coordinator_store(*reservation, store.value, approved_journal, &error),
            "read the durable canonical plan hash for the mode helper capability");

        hooks.launch_layout_worker = [&](const std::vector<uint8_t>& approved_target,
            const std::array<uint8_t, 32>&, const std::array<uint8_t, 32>&, uint32_t action_id,
            const std::array<uint8_t, 32>& precondition,
            chast::DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string*) {
            require(action_id == 1 && approved_target == target_layout &&
                precondition == recovery_executor_test_digest(before),
                "layout worker receives the exact target and durable layout precondition");
            current = target_layout;
            if (desktop_context_change) live_desktop.authentication_id ^= 1;
            receipt.process_id = 12401;
            receipt.process_created = {201, 456};
            receipt.exit_code = 0;
            receipt.result = chast::DisplayRecoveryCoordinatorWorkerResult::Submitted;
            receipt.precondition_sha256 = precondition;
            return true;
        };
        unsigned mode_launches = 0;
        hooks.launch_mode_worker = [&](const chast::DisplayRecoveryCoordinatorModeWorkerRequest& mode_request,
            chast::DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string* detail) {
            ++mode_launches;
            const uint32_t expected_action_id = mode_request.plane == 0 ? 4u : 2u;
            require(mode_request.action_id == expected_action_id && mode_request.plane < 2 &&
                mode_request.desktop_context == expected_desktop &&
                mode_request.plan_sha256 == approved_journal.plan_sha256 &&
                mode_request.action_sha256 == plan.actions[mode_request.action_id - 1].target_sha256 &&
                mode_request.precondition_sha256 == recovery_executor_test_digest(
                    recovery_executor_test_mode_bytes(mode_request.precondition)),
                "mode helper capability binds the exact plan, ordered action, plane, and precondition value");
            const auto expected_target = mode_request.plane == 0
                ? planner_mode_value(1920, 1080, 0) : planner_mode_value(1600, 900, -1600);
            const auto expected_before = mode_request.plane == 0
                ? planner_mode_value(2560, 1440, 0) : planner_mode_value(1280, 720, -1600);
            require(mode_request.target == expected_target && mode_request.precondition == expected_before,
                "mode helper receives the approved original and exact observed wanted-plane value");
            if (ambiguous_retry_case && mode_request.plane == 0 && mode_launches == 2) {
                if (detail) *detail = "simulated helper exit before changing either mode plane";
                return false;
            }
            chast::PersistentModePlaneWriteResult write_result = chast::PersistentModePlaneWriteResult::Failed;
            LONG status = DISP_CHANGE_FAILED;
            const bool written = chast::conditionally_write_persistent_display_mode_plane(
                mode_request.semantics, mode_request.plane, mode_request.precondition,
                mode_request.target, write_result, &status, detail, backend);
            require(written && write_result == chast::PersistentModePlaneWriteResult::Submitted &&
                status == DISP_CHANGE_SUCCESSFUL,
                "supervised worker seam performs the identity-bracketed conditional mode-plane write");
            if (lose_worker_receipt && mode_request.plane == 0) {
                if (detail) *detail = "simulated lost worker receipt after the exact runtime target was applied";
                return false;
            }
            receipt.process_id = 12402 + mode_request.plane;
            receipt.process_created = {202 + mode_request.plane, 456};
            receipt.exit_code = 0;
            receipt.result = chast::DisplayRecoveryCoordinatorWorkerResult::Submitted;
            receipt.precondition_sha256 = mode_request.precondition_sha256;
            return true;
        };

        chast::DisplayRecoveryCoordinatorExecutionResult result;
        if (desktop_context_change) {
            chast::DisplayRecoveryCoordinatorJournal journal;
            require(!chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks) && mode_launches == 0 && backend_state->changes == 0 &&
                chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
                journal.records.size() == 3,
                "a changed login context stops mode restoration before writing its ActionIntent");
            live_desktop = expected_desktop;
            require(chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks),
                "restoring the exact original desktop context safely resumes the approved mode action");
        } else if (ambiguous_retry_case) {
            chast::DisplayRecoveryCoordinatorJournal journal;
            require(!chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks) && mode_launches == 2 && backend_state->changes == 1 &&
                chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
                journal.records.size() == 10 && journal.records[9].kind ==
                    chast::DisplayRecoveryCoordinatorRecordKind::ActionIntent,
                "pre-submit runtime helper exit retains its durable intent after the saved plane was confirmed");
            backend_state->runtime.dmPelsWidth = 2400;
            require(!chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks) && mode_launches == 2 &&
                chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
                journal.records.size() == 10,
                "an intervening third mode value cannot cause a blind helper relaunch");
            backend_state->runtime = reservation_mode_fixture_mode(2560, 1440, 0);
            require(chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks),
                "restoring the exact recorded runtime precondition safely resumes the approved mode action");
        } else {
            require(chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks),
                "execute the approved mode actions to completion");
        }
        require(result.complete && result.completed_actions == 6 &&
            result.sources_remain_pending && backend_state->changes == 2 &&
            mode_launches == (ambiguous_retry_case ? 3u : 2u) &&
            backend_state->runtime.dmPelsWidth == 1920 && backend_state->saved.dmPelsWidth == 1600 &&
            backend_state->saved.dmPosition.x == -1600,
            "restore and independently confirm both approved mode planes while preserving saved layout fields");
        chast::DisplayRecoveryCoordinatorJournal journal;
        require(chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
            journal.records.size() == plan.actions.size() * 3 &&
            journal.records[4].kind == chast::DisplayRecoveryCoordinatorRecordKind::WorkerReceipt &&
            journal.records[10].kind == (lose_worker_receipt
                ? chast::DisplayRecoveryCoordinatorRecordKind::RecoveryReceipt
                : chast::DisplayRecoveryCoordinatorRecordKind::WorkerReceipt) &&
            journal.records[5].kind == chast::DisplayRecoveryCoordinatorRecordKind::EffectConfirmed &&
            journal.records[11].kind == chast::DisplayRecoveryCoordinatorRecordKind::EffectConfirmed,
            "persist worker/adoption receipts before separate independent mode effect confirmation");
        CloseHandle(store.value);
        store.value = INVALID_HANDLE_VALUE;
        require(DeleteFileW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != FALSE &&
            DeleteFileW(chast::display_driver_recovery_coordinator_approval_path().c_str()) != FALSE,
            "clean up only the isolated coordinator files for approved mode writes");
    };

    run_mode_write_case(4414, false);
    run_mode_write_case(4415, true);
    run_mode_write_case(4416, false, true);
    run_mode_write_case(4417, false, false, true);

    {
        CompensationBindingFixture fixture(4412);
        bind_both_recovery_dependencies(fixture);
        auto& source = fixture.prepared.source;
        const auto target = source.baseline.topology;
        release_binding_fixture_handles(fixture);
        chast::DisplayDriverRecoverySelection selection{
            fixture.topology_reference.identity.transaction_id,
            fixture.mode_reference.identity.transaction_id};
        auto reservation = chast::DisplayDriverRecoveryReservation::prepare(
            source.operation, selection, &source.error);
        require(reservation != nullptr, "reserve topology and mode sources for the mixed read/write plan");
        if (reservation) {
            chast::DisplayUninstallTopology changed;
            std::vector<uint8_t> before;
            std::string error;
            require(chast::decode_display_uninstall_topology(target, changed, &error) &&
                !changed.layout.paths.empty(), "decode the mixed-plan topology fixture");
            const auto expected_desktop = changed.desktop;
            const auto mode_index = changed.layout.paths.back().sourceInfo.modeInfoIdx;
            require(mode_index < changed.layout.modes.size(), "mixed-plan fixture retains a source mode");
            changed.layout.modes[mode_index].sourceMode.position.x += 24;
            require(chast::encode_display_uninstall_topology(changed, before, &error),
                "construct the stable mixed-plan pre-action layout");
            auto current = before;

            auto backend_state = std::make_shared<ReservationModeBackendState>();
            backend_state->runtime = reservation_mode_fixture_mode(1920, 1080, 0);
            backend_state->saved = reservation_mode_fixture_mode(1600, 900, -1600);
            auto backend = std::make_shared<ReservationModeBackend>(backend_state);
            chast::DisplayRecoveryCoordinatorPlanRequest request;
            request.target_layout = target;
            request.sources.push_back({chast::DisplayRecoveryKind::Topology,
                fixture.topology_reference.identity.transaction_id,
                Disposition::RestoreToSelectedTarget});
            request.sources.push_back({chast::DisplayRecoveryKind::PersistentMode,
                fixture.mode_reference.identity.transaction_id,
                Disposition::PreserveObservedValue});
            request.mode_targets.push_back({fixture.mode_reference.identity.transaction_id, 0,
                planner_mode_value(1920, 1080, 0)});
            request.mode_targets.push_back({fixture.mode_reference.identity.transaction_id, 1,
                planner_mode_value(1600, 900, -1600)});
            chast::DisplayRecoveryCoordinatorExecutionHooks hooks;
            hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) {
                bytes = current;
                return true;
            };
            hooks.current_desktop_context = [&](chast::DisplayUninstallDesktopContext& context, std::string*) {
                context = expected_desktop;
                return true;
            };
            hooks.desktop_ready = [](const auto&, std::string*) { return true; };
            hooks.mode_backend = backend;
            chast::DisplayDriverRecoveryObservationHooks observation_hooks;
            observation_hooks.current_topology = hooks.current_topology;
            observation_hooks.desktop_ready = hooks.desktop_ready;
            chast::DisplayRecoveryCoordinatorPlan plan;
            const bool built = chast::build_display_recovery_coordinator_plan(
                *reservation, request, plan, &error, backend, observation_hooks);
            if (!built) std::printf("mixed layout/mode plan failed: %s\n", error.c_str());
            require(built && plan.actions.size() == 4 && plan.actions.front().kind == Kind::RestoreLayout &&
                plan.actions[1].kind == Kind::VerifySavedMode &&
                plan.actions[2].kind == Kind::VerifyRuntimeMode &&
                plan.actions.back().kind == Kind::VerifyLayout,
                "build a layout restore followed by saved/runtime mode and final layout checks");
            std::vector<uint8_t> plan_bytes;
            require(chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
                "encode the exact mixed plan before approval");
            Handle store;
            store.value = chast::create_display_recovery_coordinator_store(*reservation, plan_bytes, &error);
            require(store.value != INVALID_HANDLE_VALUE, "publish the isolated mixed plan");
            if (store.value != INVALID_HANDLE_VALUE) {
                chast::DisplayRecoveryCoordinatorReview review;
                chast::DisplayRecoveryCoordinatorApproval approval;
                require(chast::review_display_recovery_coordinator_plan(*reservation, store.value, review, &error) &&
                    chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
                        review.canonical_plan_sha256_hex, approval, &error),
                    "approve the exact mixed plan with preserved mode planes");
                hooks.launch_layout_worker = [&](const std::vector<uint8_t>& approved_target,
                    const std::array<uint8_t, 32>&, const std::array<uint8_t, 32>&, uint32_t action_id,
                    const std::array<uint8_t, 32>& precondition,
                    chast::DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string*) {
                    require(action_id == 1 && approved_target == target,
                        "mixed-plan worker receives only the approved layout target");
                    current = target;
                    receipt.process_id = 12347;
                    receipt.process_created = {125, 456};
                    receipt.exit_code = 0;
                    receipt.result = chast::DisplayRecoveryCoordinatorWorkerResult::Submitted;
                    receipt.precondition_sha256 = precondition;
                    return true;
                };
                chast::DisplayRecoveryCoordinatorExecutionResult result;
                chast::DisplayRecoveryCoordinatorJournal journal;
                require(chast::execute_display_recovery_coordinator_plan(
                        *reservation, store.value, result, &error, hooks) &&
                    result.complete && result.completed_actions == 4 &&
                    backend_state->changes == 0 &&
                    chast::load_display_recovery_coordinator_store(
                        *reservation, store.value, journal, &error) &&
                    journal.records.size() == plan.actions.size() * 3 &&
                    journal.records[4].kind == chast::DisplayRecoveryCoordinatorRecordKind::ObservationReceipt &&
                    journal.records[7].kind == chast::DisplayRecoveryCoordinatorRecordKind::ObservationReceipt,
                    "restore layout, independently verify both preserved mode planes, and leave mode writes at zero");
                CloseHandle(store.value);
                store.value = INVALID_HANDLE_VALUE;
                require(DeleteFileW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != FALSE &&
                    DeleteFileW(chast::display_driver_recovery_coordinator_approval_path().c_str()) != FALSE,
                    "clean up only the isolated mixed coordinator plan");
            }
        }
    }
    display_recovery_coordinator_mode_helper_crash_test();
    std::printf("approved layout and mode recovery coordinator execution scenarios passed\n");
}

int display_recovery_coordinator_crash_owner(int argc, wchar_t** argv) {
    if (argc != 5 || std::wstring(argv[1]) != L"--recovery-coordinator-crash-owner") return 2;
    Mapping mapping(map_name(), false);
    custody_load_context();
    const auto narrow = [](const wchar_t* value) {
        std::string out;
        for (; *value; ++value) out.push_back(static_cast<char>(*value));
        return out;
    };
    const std::string operation = narrow(argv[2]);
    const std::string topology_id = narrow(argv[3]);
    const unsigned crash_stage = static_cast<unsigned>(std::stoul(argv[4]));
    require(crash_stage == 1 || crash_stage == 2, "crash child receives one bounded fault-injection stage");

    chast::DisplayDriverRecoverySelection selection{topology_id, {}};
    std::string error;
    auto reservation = chast::DisplayDriverRecoveryReservation::prepare(operation, selection, &error);
    require(reservation && reservation->active(), "crash child acquires the exact joint recovery reservation");
    Handle store;
    store.value = chast::open_display_recovery_coordinator_store(*reservation, &error);
    require(store.value != INVALID_HANDLE_VALUE, "crash child opens the exact approved pending coordinator journal");

    chast::DisplayRecoveryCoordinatorExecutionHooks hooks;
    hooks.current_topology = [](std::vector<uint8_t>& bytes, std::string* detail) {
        return recovery_coordinator_crash_read_layout(bytes, detail);
    };
    hooks.desktop_ready = [](const auto&, std::string*) { return true; };
    hooks.launch_layout_worker = [crash_stage](const std::vector<uint8_t>& target,
        const std::array<uint8_t, 32>&, const std::array<uint8_t, 32>&, uint32_t action_id,
        const std::array<uint8_t, 32>&, chast::DisplayRecoveryCoordinatorWorkerReceipt&,
        std::string* detail) {
        require(action_id == 1 && !target.empty(), "crash child reaches only the approved first layout action");
        if (crash_stage == 2 && !recovery_coordinator_crash_write_layout(target, detail)) return false;
        InterlockedExchange(&state->checkpoint, static_cast<LONG>(60 + crash_stage));
        Sleep(INFINITE);
        return false;
    };
    chast::DisplayRecoveryCoordinatorExecutionResult result;
    chast::execute_display_recovery_coordinator_plan(*reservation, store.value, result, &error, hooks);
    return 91;
}

void display_recovery_coordinator_crash_takeover_tests() {
    using Disposition = chast::DisplayRecoveryCoordinatorDisposition;
    using Kind = chast::DisplayRecoveryCoordinatorActionKind;

    for (const unsigned crash_stage : {1u, 2u}) {
        CompensationBindingFixture fixture(4412 + crash_stage);
        bind_both_recovery_dependencies(fixture);
        auto& source = fixture.prepared.source;
        const std::string operation = source.operation;
        const std::string topology_id = fixture.topology_reference.identity.transaction_id;
        const auto target = source.baseline.topology;
        release_binding_fixture_handles(fixture);
        require(DeleteFileW(chast::display_persistent_mode_store_path().c_str()) != FALSE &&
            DeleteFileW(fixture.mode_binding_path.c_str()) != FALSE,
            "remove the unselected mode dependency before coordinator crash injection");

        std::string error;
        chast::DisplayDriverRecoverySelection selection{topology_id, {}};
        auto reservation = chast::DisplayDriverRecoveryReservation::prepare(operation, selection, &error);
        require(reservation && reservation->active(), "prepare the exact topology-only crash fixture reservation");
        if (!reservation) continue;

        chast::DisplayUninstallTopology changed;
        require(chast::decode_display_uninstall_topology(target, changed, &error) &&
            !changed.layout.paths.empty(), "decode the target before constructing a crash fixture state");
        const auto mode_index = changed.layout.paths.back().sourceInfo.modeInfoIdx;
        require(mode_index < changed.layout.modes.size(), "crash fixture retains its last source mode");
        changed.layout.modes[mode_index].sourceMode.position.x += 24;
        std::vector<uint8_t> before;
        require(chast::encode_display_uninstall_topology(changed, before, &error),
            "encode a distinct but valid pre-action layout for process-crash recovery");

        chast::DisplayRecoveryCoordinatorPlanRequest request;
        request.target_layout = target;
        request.sources.push_back({chast::DisplayRecoveryKind::Topology, topology_id,
            Disposition::RestoreToSelectedTarget});
        chast::DisplayRecoveryCoordinatorPlan plan;
        chast::DisplayDriverRecoveryObservationHooks observation_hooks;
        observation_hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) {
            bytes = before;
            return true;
        };
        observation_hooks.desktop_ready = [](const auto&, std::string*) { return true; };
        require(chast::build_display_recovery_coordinator_plan(*reservation, request, plan, &error, {},
                observation_hooks) && plan.actions.size() == 2 &&
            plan.actions.front().kind == Kind::RestoreLayout && plan.actions.back().kind == Kind::VerifyLayout,
            "build the exact approved layout restore and verification DAG for crash recovery");

        std::vector<uint8_t> plan_bytes;
        require(chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
            "encode the crash fixture's canonical plan");
        Handle store;
        store.value = chast::create_display_recovery_coordinator_store(*reservation, plan_bytes, &error);
        require(store.value != INVALID_HANDLE_VALUE, "publish the crash fixture's pending plan");
        if (store.value == INVALID_HANDLE_VALUE) continue;
        chast::DisplayRecoveryCoordinatorReview review;
        chast::DisplayRecoveryCoordinatorApproval approval;
        require(chast::review_display_recovery_coordinator_plan(*reservation, store.value, review, &error) &&
            chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
                review.canonical_plan_sha256_hex, approval, &error),
            "approve only the exact canonical crash fixture plan");
        CloseHandle(store.value);
        store.value = INVALID_HANDLE_VALUE;
        reservation.reset();

        const auto layout_path = fixture.prepared.source.directory.root + L"\\coordinator-current-layout.bin";
        require(SetEnvironmentVariableW(L"CHAST_RECOVERY_COORDINATOR_CRASH_LAYOUT", layout_path.c_str()),
            "publish the isolated synthetic desktop-state path to both processes");
        require(recovery_coordinator_crash_write_layout(before, &error),
            "persist the initial synthetic desktop state for the child and recovery owner");
        const auto map = L"chast-recovery-coordinator-crash-" + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(crash_stage);
        require(SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", map.c_str()),
            "publish the isolated crash-checkpoint mapping name");
        Mapping shared(map, true);

        std::wstring command = L"\"" + executable() + L"\" --recovery-coordinator-crash-owner " +
            std::wstring(operation.begin(), operation.end()) + L" " +
            std::wstring(topology_id.begin(), topology_id.end()) + L" " + std::to_wstring(crash_stage);
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE,
                CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child) != FALSE,
            "launch a separate coordinator process against the exact approved pending plan");
        struct ChildGuard {
            HANDLE process = nullptr;
            HANDLE thread = nullptr;
            ~ChildGuard() {
                if (thread) CloseHandle(thread);
                if (process) {
                    if (WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
                        TerminateProcess(process, 99);
                        WaitForSingleObject(process, 5000);
                    }
                    CloseHandle(process);
                }
            }
        } guard{child.hProcess, child.hThread};
        require(until([&] { return state->checkpoint == static_cast<LONG>(60 + crash_stage); }, 15000),
            "child reaches the selected crash boundary after the durable intent and before its worker receipt");
        require(TerminateProcess(child.hProcess, 99) != FALSE &&
            WaitForSingleObject(child.hProcess, 5000) == WAIT_OBJECT_0,
            "terminate the coordinator process at the selected durable-action boundary");
        guard.process = nullptr;
        CloseHandle(child.hProcess);

        std::vector<uint8_t> interrupted_state;
        require(recovery_coordinator_crash_read_layout(interrupted_state, &error) &&
            interrupted_state == (crash_stage == 1 ? before : target),
            "the synthetic external desktop state reflects exactly the selected crash boundary");

        reservation = chast::DisplayDriverRecoveryReservation::prepare(operation, selection, &error);
        require(reservation && reservation->active(),
            "a fresh process owner reacquires every source lock and the topology lease after coordinator death");
        if (!reservation) continue;
        store.value = chast::open_display_recovery_coordinator_store(*reservation, &error);
        require(store.value != INVALID_HANDLE_VALUE, "fresh owner reopens the same protected pending journal");
        if (store.value == INVALID_HANDLE_VALUE) continue;
        chast::DisplayRecoveryCoordinatorJournal journal;
        require(chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
            journal.records.size() == 1 && journal.records[0].kind ==
                chast::DisplayRecoveryCoordinatorRecordKind::ActionIntent,
            "coordinator death leaves a complete durable intent and no fabricated worker/effect receipt");

        chast::DisplayRecoveryCoordinatorExecutionHooks hooks;
        hooks.current_topology = [](std::vector<uint8_t>& bytes, std::string* detail) {
            return recovery_coordinator_crash_read_layout(bytes, detail);
        };
        hooks.desktop_ready = [](const auto&, std::string*) { return true; };
        unsigned launches = 0;
        hooks.launch_layout_worker = [&](const std::vector<uint8_t>& approved_target,
            const std::array<uint8_t, 32>&, const std::array<uint8_t, 32>&, uint32_t action_id,
            const std::array<uint8_t, 32>& precondition,
            chast::DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string* detail) {
            ++launches;
            require(crash_stage == 1 && action_id == 1 && approved_target == target,
                "retry is allowed only from the exact pre-action state and approved action");
            if (!recovery_coordinator_crash_write_layout(approved_target, detail)) return false;
            receipt.process_id = 12348;
            receipt.process_created = {126, 456};
            receipt.exit_code = 0;
            receipt.result = chast::DisplayRecoveryCoordinatorWorkerResult::Submitted;
            receipt.precondition_sha256 = precondition;
            return true;
        };
        chast::DisplayRecoveryCoordinatorExecutionResult result;
        require(chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                result, &error, hooks) && result.complete && result.completed_actions == 2 &&
            result.sources_remain_pending && launches == (crash_stage == 1 ? 1u : 0u),
            "fresh coordinator retries an unchanged precondition or adopts the exact already-restored target");
        require(recovery_coordinator_crash_read_layout(interrupted_state, &error) && interrupted_state == target &&
            chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
            journal.records.size() == 6 &&
            journal.records[1].kind == (crash_stage == 1
                ? chast::DisplayRecoveryCoordinatorRecordKind::WorkerReceipt
                : chast::DisplayRecoveryCoordinatorRecordKind::RecoveryReceipt) &&
            journal.records[2].kind == chast::DisplayRecoveryCoordinatorRecordKind::EffectConfirmed &&
            journal.records[5].kind == chast::DisplayRecoveryCoordinatorRecordKind::EffectConfirmed,
            "recovered progress records the correct retry/adoption receipt and independently confirms every action");

        CloseHandle(store.value);
        store.value = INVALID_HANDLE_VALUE;
        reservation.reset();
        require(DeleteFileW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != FALSE &&
            DeleteFileW(chast::display_driver_recovery_coordinator_approval_path().c_str()) != FALSE &&
            DeleteFileW(layout_path.c_str()) != FALSE,
            "remove only the completed isolated coordinator, approval and synthetic-layout fixtures");
        SetEnvironmentVariableW(L"CHAST_RECOVERY_COORDINATOR_CRASH_LAYOUT", nullptr);
        std::printf("coordinator crash boundary %u recovered with exact pending evidence\n", crash_stage);
    }
}

int display_recovery_coordinator_helper_handoff_tests() {
    if (!chast::process_is_elevated_administrator()) {
        std::printf("SKIP: helper handoff test requires an elevated administrator process\n");
        return 77;
    }

    std::string error;
    std::vector<uint8_t> before;
    if (!chast::capture_display_uninstall_topology(before, &error)) {
        std::printf("SKIP: cannot capture the active desktop topology: %s\n", error.c_str());
        return 77;
    }
    chast::DisplayUninstallTopology target_topology;
    if (!chast::decode_display_uninstall_topology(before, target_topology, &error) ||
        target_topology.layout.paths.empty() || target_topology.layout.modes.empty()) {
        std::printf("SKIP: active desktop has no complete CCD path/mode topology\n");
        return 77;
    }
    const auto mode_index = target_topology.layout.paths.front().sourceInfo.modeInfoIdx;
    if (mode_index >= target_topology.layout.modes.size()) {
        std::printf("SKIP: active desktop path has no source mode\n");
        return 77;
    }
    auto& x = target_topology.layout.modes[mode_index].sourceMode.position.x;
    x = x == LONG_MAX ? x - 1 : x + 1;
    std::vector<uint8_t> target;
    if (!chast::encode_display_uninstall_topology(target_topology, target, &error) || target == before) {
        std::printf("SKIP: cannot create a distinct, well-formed no-write helper target: %s\n", error.c_str());
        return 77;
    }
    if (!chast::display_uninstall_desktop_ready(target_topology.desktop, &error)) {
        std::printf("SKIP: the active desktop is not ready for a scoped helper check: %s\n", error.c_str());
        return 77;
    }

    std::array<uint8_t, 32> plan_digest{};
    std::array<uint8_t, 32> action_digest{};
    std::array<uint8_t, 32> deliberately_wrong_precondition{};
    plan_digest.fill(0x31);
    action_digest.fill(0x62);
    deliberately_wrong_precondition.fill(0xa5);
    chast::DisplayRecoveryCoordinatorWorkerReceipt receipt;
    const bool launched = chast::launch_display_recovery_coordinator_layout_worker(
        target, plan_digest, action_digest, 1, deliberately_wrong_precondition, receipt, &error);
    const std::string worker_error = error;

    std::vector<uint8_t> after;
    require(chast::capture_display_uninstall_topology(after, &error),
        "recapture the real topology after the helper's precondition rejection");
    std::printf("helper handoff diagnostic: launched=%d pid=%lu exit=%lu result=%u system=%lu stable=%d error=%s\n",
        launched ? 1 : 0, receipt.process_id, receipt.exit_code, static_cast<unsigned>(receipt.result),
        receipt.system_error, before == after ? 1 : 0, worker_error.c_str());
    require(!launched && receipt.process_id != 0 &&
        (receipt.process_created.dwLowDateTime != 0 || receipt.process_created.dwHighDateTime != 0) &&
        receipt.exit_code == 8 && receipt.result == chast::DisplayRecoveryCoordinatorWorkerResult::Rejected &&
        receipt.system_error == ERROR_REVISION_MISMATCH &&
        receipt.precondition_sha256 == deliberately_wrong_precondition && before == after,
        "launch the real helper in its assigned Job, read its shared-memory rejection receipt, and prove no display change occurred");
    std::printf("real helper handoff rejected stale precondition without changing the desktop\n");
    return 0;
}

int display_recovery_coordinator_mode_handoff_tests() {
    if (!chast::process_is_elevated_administrator()) {
        std::printf("SKIP: mode helper handoff test requires an elevated administrator process\n");
        return 77;
    }

    std::string error;
    std::vector<uint8_t> before;
    require(chast::capture_display_uninstall_topology(before, &error),
        "capture the active desktop before testing a mode helper rejection");
    chast::DisplayUninstallTopology before_snapshot;
    require(chast::decode_display_uninstall_topology(before, before_snapshot, &error),
        "decode the current desktop identity for the supervised mode helper request");
    chast::DisplayRecoveryCoordinatorModeWorkerRequest request;
    request.semantics.device = L"CHAST-NONEXISTENT-MODE-DEVICE";
    request.semantics.monitor = L"\\\\?\\display#chast-nonexistent";
    request.semantics.adapter = {0x435354, 1};
    request.desktop_context = before_snapshot.desktop;
    request.plane = 0;
    request.precondition = planner_mode_value(1920, 1080, 0);
    request.target = planner_mode_value(2560, 1440, 0);
    request.action_id = 2;
    request.plan_sha256.fill(0x31);
    request.action_sha256.fill(0x62);
    request.precondition_sha256 = recovery_executor_test_digest(
        recovery_executor_test_mode_bytes(request.precondition));

    chast::DisplayRecoveryCoordinatorWorkerReceipt receipt;
    const bool launched = chast::launch_display_recovery_coordinator_mode_worker(request, receipt, &error);
    const std::string worker_error = error;
    std::vector<uint8_t> after;
    require(chast::capture_display_uninstall_topology(after, &error),
        "recapture the active desktop after the rejected mode helper request");
    std::printf("mode helper handoff diagnostic: launched=%d pid=%lu exit=%lu result=%u system=%lu stable=%d error=%s\n",
        launched ? 1 : 0, receipt.process_id, receipt.exit_code, static_cast<unsigned>(receipt.result),
        receipt.system_error, before == after ? 1 : 0, worker_error.c_str());
    require(!launched && receipt.process_id != 0 &&
        (receipt.process_created.dwLowDateTime != 0 || receipt.process_created.dwHighDateTime != 0) &&
        receipt.exit_code == 7 && receipt.result == chast::DisplayRecoveryCoordinatorWorkerResult::Rejected &&
        receipt.system_error == ERROR_REVISION_MISMATCH &&
        receipt.precondition_sha256 == request.precondition_sha256 && before == after,
        "launch the real supervised mode helper, read its identity-bound rejection receipt, and prove the desktop is unchanged");
    request.desktop_context.authentication_id ^= 1;
    chast::DisplayRecoveryCoordinatorWorkerReceipt context_receipt;
    const bool context_launched = chast::launch_display_recovery_coordinator_mode_worker(
        request, context_receipt, &error);
    require(!context_launched && context_receipt.process_id != 0 && context_receipt.exit_code == 6 &&
        context_receipt.result == chast::DisplayRecoveryCoordinatorWorkerResult::Rejected &&
        context_receipt.system_error == ERROR_ACCESS_DENIED && before == after,
        "real mode helper rejects a mismatched original login identity before attempting a display mode API");
    std::printf("real mode helper rejected an unavailable device without changing the desktop\n");
    return 0;
}

int display_recovery_coordinator_job_close_wait_worker(int argc, wchar_t** argv) {
    if (argc != 3 || std::wstring(argv[1]) != L"--recovery-coordinator-job-close-wait-worker") return 2;
    uintptr_t raw = 0;
    for (const wchar_t* digit = argv[2]; *digit; ++digit) {
        if (*digit < L'0' || *digit > L'9' ||
            raw > (std::numeric_limits<uintptr_t>::max() - (*digit - L'0')) / 10) return 2;
        raw = raw * 10 + (*digit - L'0');
    }
    if (!raw || raw == std::numeric_limits<uintptr_t>::max()) return 2;
    HANDLE ready = reinterpret_cast<HANDLE>(raw);
    DWORD flags = 0;
    if (!GetHandleInformation(ready, &flags) || !(flags & HANDLE_FLAG_INHERIT) || !SetEvent(ready)) return 3;
    Sleep(INFINITE);
    return 4;
}

void display_recovery_coordinator_job_close_tests() {
    struct LocalHandle {
        HANDLE value = nullptr;
        explicit LocalHandle(HANDLE handle = nullptr) : value(handle) {}
        LocalHandle(const LocalHandle&) = delete;
        LocalHandle& operator=(const LocalHandle&) = delete;
        ~LocalHandle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
        void close() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); value = nullptr; }
    };

    LocalHandle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    require(job.value && SetInformationJobObject(job.value, JobObjectExtendedLimitInformation,
            &limits, sizeof(limits)) != FALSE,
        "create a kill-on-job-close fixture without touching display state");
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    LocalHandle ready(CreateEventW(&security, TRUE, FALSE, nullptr));
    require(ready.value != nullptr, "create the sole inheritable ready event for the child");

    std::array<wchar_t, 32768> module{};
    const DWORD length = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    require(length != 0 && length < module.size(), "resolve the test executable for the suspended child");
    const std::wstring executable(module.data(), length);
    const std::wstring command = L"\"" + executable + L"\" --recovery-coordinator-job-close-wait-worker " +
        std::to_wstring(reinterpret_cast<uintptr_t>(ready.value));
    PROCESS_INFORMATION child{};
    std::string error;
    require(chast::create_display_recovery_coordinator_supervised_process(
            executable, command, ready.value, job.value, child, &error),
        "create a suspended child with the production handle whitelist and Job assignment");
    LocalHandle process(child.hProcess), thread(child.hThread);
    BOOL assigned = FALSE;
    require(IsProcessInJob(process.value, job.value, &assigned) != FALSE && assigned,
        "verify the suspended test child belongs to the exact kill-on-close Job");
    require(ResumeThread(thread.value) != DWORD(-1), "resume the child to its ready wait");
    thread.close();
    const DWORD ready_wait = WaitForSingleObject(ready.value, 5000);
    job.close();
    const DWORD child_wait = WaitForSingleObject(process.value, 5000);
    require(ready_wait == WAIT_OBJECT_0 && child_wait == WAIT_OBJECT_0,
        "closing the coordinator's final Job handle terminates its waiting child");
    std::printf("kill-on-job-close terminated the waiting child after coordinator handle closure\n");
}

void display_recovery_coordinator_helper_timeout_tests() {
    struct LocalHandle {
        HANDLE value = nullptr;
        explicit LocalHandle(HANDLE handle = nullptr) : value(handle) {}
        LocalHandle(const LocalHandle&) = delete;
        LocalHandle& operator=(const LocalHandle&) = delete;
        ~LocalHandle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
        void close() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); value = nullptr; }
    };

    LocalHandle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    require(job.value && SetInformationJobObject(job.value, JobObjectExtendedLimitInformation,
            &limits, sizeof(limits)) != FALSE,
        "create a kill-on-close Job for the timeout test child");
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    LocalHandle ready(CreateEventW(&security, TRUE, FALSE, nullptr));
    require(ready.value != nullptr, "create the timeout child's inheritable ready event");

    std::array<wchar_t, 32768> module{};
    const DWORD length = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    require(length != 0 && length < module.size(), "resolve the test executable for the timeout child");
    const std::wstring executable(module.data(), length);
    const std::wstring command = L"\"" + executable + L"\" --recovery-coordinator-job-close-wait-worker " +
        std::to_wstring(reinterpret_cast<uintptr_t>(ready.value));
    PROCESS_INFORMATION child{};
    std::string error;
    require(chast::create_display_recovery_coordinator_supervised_process(
            executable, command, ready.value, job.value, child, &error),
        "create the timeout child with the production handle whitelist and Job assignment");
    LocalHandle process(child.hProcess), thread(child.hThread);
    require(ResumeThread(thread.value) != DWORD(-1), "resume the timeout child");
    thread.close();
    require(WaitForSingleObject(ready.value, 5000) == WAIT_OBJECT_0,
        "wait until the child is running before starting the timeout");

    DWORD exit_code = 0;
    const bool completed = chast::wait_display_recovery_coordinator_supervised_process(
        process.value, job.value, 50, 5000, exit_code, &error);
    DWORD observed_exit_code = STILL_ACTIVE;
    require(!completed && error.find("timed out") != std::string::npos &&
            WaitForSingleObject(process.value, 0) == WAIT_OBJECT_0 &&
            GetExitCodeProcess(process.value, &observed_exit_code) != FALSE &&
            observed_exit_code == 92,
        "timeout must terminate and drain the helper Job while preserving a retryable pending action");

    LocalHandle fallback_ready(CreateEventW(&security, TRUE, FALSE, nullptr));
    require(fallback_ready.value != nullptr, "create the fallback child's inheritable ready event");
    const std::wstring fallback_command = L"\"" + executable + L"\" --recovery-coordinator-job-close-wait-worker " +
        std::to_wstring(reinterpret_cast<uintptr_t>(fallback_ready.value));
    PROCESS_INFORMATION fallback_child{};
    require(chast::create_display_recovery_coordinator_supervised_process(
            executable, fallback_command, fallback_ready.value, job.value, fallback_child, &error),
        "create the fallback child with the production handle whitelist and Job assignment");
    LocalHandle fallback_process(fallback_child.hProcess), fallback_thread(fallback_child.hThread);
    require(ResumeThread(fallback_thread.value) != DWORD(-1), "resume the fallback child");
    fallback_thread.close();
    require(WaitForSingleObject(fallback_ready.value, 5000) == WAIT_OBJECT_0,
        "wait until the fallback child is running before starting its timeout");

    exit_code = 0;
    error.clear();
    const bool fallback_completed = chast::wait_display_recovery_coordinator_supervised_process(
        fallback_process.value, fallback_ready.value, 50, 5000, exit_code, &error);
    observed_exit_code = STILL_ACTIVE;
    require(!fallback_completed && error.find("timed out") != std::string::npos &&
            WaitForSingleObject(fallback_process.value, 0) == WAIT_OBJECT_0 &&
            GetExitCodeProcess(fallback_process.value, &observed_exit_code) != FALSE &&
            observed_exit_code == 92,
        "when Job termination fails, timeout must terminate and drain the child process directly");
    std::printf("supervised helper timeout terminated and drained children through Job and process fallback; pending action remains retryable\n");
}
