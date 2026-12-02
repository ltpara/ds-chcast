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

struct DisplayRecoveryCoordinatorExecutionResult {
    uint32_t completed_actions = 0;
    uint32_t total_actions = 0;
    bool complete = false;
    bool sources_remain_pending = true;
};

struct DisplayRecoveryCoordinatorExecutionHooks {
    DisplayUninstallTopologyReader current_topology;
    std::function<bool(const DisplayUninstallDesktopContext&, std::string*)> desktop_ready;
    std::shared_ptr<PersistentDisplayModeBackend> mode_backend;
    // Tests may replace the isolated helper launch with a deterministic fake.
    // Product callers leave this empty and use chast-display-guard.exe.
    std::function<bool(const std::vector<uint8_t>&, const std::array<uint8_t, 32>&,
        const std::array<uint8_t, 32>&, uint32_t, const std::array<uint8_t, 32>&,
        DisplayRecoveryCoordinatorWorkerReceipt&, std::string*)> launch_layout_worker;
};

// Runs only RestoreLayout and VerifyLayout actions from an exactly approved
// plan. A write is issued by a kill-on-owner-close helper job, conditioned on
// the exact pre-action topology. Mode and PnP writes remain unsupported.
bool execute_display_recovery_coordinator_plan(
    DisplayDriverRecoveryReservation& reservation, HANDLE store,
    DisplayRecoveryCoordinatorExecutionResult& result, std::string* error,
    const DisplayRecoveryCoordinatorExecutionHooks& hooks = {});

bool execute_pending_display_recovery_coordinator_plan(
    DisplayRecoveryCoordinatorExecutionResult& result, std::string* error);

// Entry point for chast-display-guard.exe. The worker accepts one inherited,
// narrowly scoped shared-memory request and never opens coordinator stores.
int run_display_recovery_coordinator_layout_worker(int argc, wchar_t** argv);

} // namespace chast
