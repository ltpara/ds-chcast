#pragma once
#include "win/display_driver_compensation_store.h"

namespace chast {
struct DisplayDriverCompensationRunResult {
    DisplayDriverCompensationState progress;
    DisplayDriverCompensationFinalization finalization;
    bool pending = false;
    bool persistent_mode_archived = false;
    bool topology_archived = false;
};
// Explicit local operator request. Reopens the same operation between actions,
// creates at most one authorization and never retries unknown/submitted work.
// Timeout leaves the independent coordinator holding its recovery resources.
// Completed means both journals and the joint decision were archived, not just
// that a worker exited. CCF1 archival alone uses the separate resume API.
bool run_display_driver_compensation_rollback(const std::string& operation_id,
    bool approved, DWORD timeout_ms, DisplayDriverCompensationRunResult& result, std::string* error);
// Shared CLI dispatch. Rechecks action, ID, approval and administrator.
int execute_display_driver_compensation_command(const VdisplayCommand& command,
    const std::function<void(const std::string&)>& log);
} // namespace chast
