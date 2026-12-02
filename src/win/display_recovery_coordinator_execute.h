#pragma once

#include "win/display_recovery_coordinator_verify.h"

namespace chast {

enum class DisplayRecoveryCoordinatorWorkerResult : uint32_t {
    None = 0,
    Submitted = 1,
    AlreadyTarget = 2,
    Rejected = 3,
    Failed = 4,
};

struct DisplayRecoveryCoordinatorWorkerReceipt {
    DWORD process_id = 0;
    FILETIME process_created{};
    DWORD exit_code = 0;
    DisplayRecoveryCoordinatorWorkerResult result = DisplayRecoveryCoordinatorWorkerResult::None;
    DWORD system_error = 0;
    std::array<uint8_t, 32> precondition_sha256{};
};

struct DisplayRecoveryCoordinatorModeWorkerRequest {
    PersistentDisplayModeSemantics semantics;
    DisplayUninstallDesktopContext desktop_context;
    uint32_t plane = UINT32_MAX;
    PersistentModeSemanticValue precondition;
    PersistentModeSemanticValue target;
    uint32_t action_id = 0;
    std::array<uint8_t, 32> plan_sha256{};
    std::array<uint8_t, 32> action_sha256{};
    std::array<uint8_t, 32> precondition_sha256{};
};

struct DisplayRecoveryCoordinatorExecutionResult {
    uint32_t completed_actions = 0;
    uint32_t total_actions = 0;
    bool complete = false;
    bool sources_remain_pending = true;
};

struct DisplayRecoveryCoordinatorExecutionHooks {
    DisplayUninstallTopologyReader current_topology;
    std::function<bool(DisplayUninstallDesktopContext&, std::string*)> current_desktop_context;
    std::function<bool(const DisplayUninstallDesktopContext&, std::string*)> desktop_ready;
    std::shared_ptr<PersistentDisplayModeBackend> mode_backend;
    // Tests may replace the isolated helper launch with a deterministic fake.
    // Product callers leave this empty and use chast-display-guard.exe.
    std::function<bool(const std::vector<uint8_t>&, const std::array<uint8_t, 32>&,
        const std::array<uint8_t, 32>&, uint32_t, const std::array<uint8_t, 32>&,
        DisplayRecoveryCoordinatorWorkerReceipt&, std::string*)> launch_layout_worker;
    // Tests can replace the isolated mode helper with a deterministic fake.
    // Product callers leave this empty and use chast-display-guard.exe.
    std::function<bool(const DisplayRecoveryCoordinatorModeWorkerRequest&,
        DisplayRecoveryCoordinatorWorkerReceipt&, std::string*)> launch_mode_worker;
};

// Starts the production display-guard helper with a single inherited request
// mapping and a kill-on-close supervision job. On a rejected helper response,
// the function returns false but leaves the child receipt populated for audit.
bool launch_display_recovery_coordinator_layout_worker(
    const std::vector<uint8_t>& target,
    const std::array<uint8_t, 32>& plan_sha256,
    const std::array<uint8_t, 32>& action_sha256,
    uint32_t action_id,
    const std::array<uint8_t, 32>& precondition_sha256,
    DisplayRecoveryCoordinatorWorkerReceipt& receipt,
    std::string* error);

// Starts the production display-guard helper for one conditional runtime or
// saved-mode write, with the same single-handle, kill-on-close supervision.
bool launch_display_recovery_coordinator_mode_worker(
    const DisplayRecoveryCoordinatorModeWorkerRequest& request,
    DisplayRecoveryCoordinatorWorkerReceipt& receipt,
    std::string* error);

// Creates a suspended child in the supplied job. The child inherits exactly
// one caller-selected handle. On success the caller owns both returned process
// handles and must resume or terminate the child before releasing the job.
bool create_display_recovery_coordinator_supervised_process(
    const std::wstring& executable,
    const std::wstring& command_line,
    HANDLE inherited_handle,
    HANDLE job,
    PROCESS_INFORMATION& process,
    std::string* error);

// Waits for one child in its dedicated Job. Timeout or wait failure terminates
// the Job and drains the child before returning failure.
bool wait_display_recovery_coordinator_supervised_process(
    HANDLE process,
    HANDLE job,
    DWORD timeout_ms,
    DWORD drain_ms,
    DWORD& exit_code,
    std::string* error);

// Runs approved layout and mode-plane restores plus read-only verification.
// Every write is issued by a kill-on-owner-close helper job and conditioned on
// the exact, identity-bracketed pre-action state. Adapter and PnP writes remain
// unsupported.
bool execute_display_recovery_coordinator_plan(
    DisplayDriverRecoveryReservation& reservation, HANDLE store,
    DisplayRecoveryCoordinatorExecutionResult& result, std::string* error,
    const DisplayRecoveryCoordinatorExecutionHooks& hooks = {});

bool execute_pending_display_recovery_coordinator_plan(
    DisplayRecoveryCoordinatorExecutionResult& result, std::string* error);

// Entry point for chast-display-guard.exe. The worker accepts one inherited,
// narrowly scoped shared-memory request and never opens coordinator stores.
int run_display_recovery_coordinator_layout_worker(int argc, wchar_t** argv);
int run_display_recovery_coordinator_mode_worker(int argc, wchar_t** argv);

} // namespace chast
