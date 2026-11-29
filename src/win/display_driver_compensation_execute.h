#pragma once
#include "win/display_driver_adapter_restore.h"
#include "win/display_driver_layout_restore.h"

namespace chast {
bool next_display_driver_compensation_adapter(const DisplayDriverCompensationState& record,
    uint32_t& index, std::string* error);
bool next_display_driver_compensation_desktop(const DisplayDriverCompensationState& record,
    DisplayDriverCompensationPhase& intent, std::string* error);
// Called only by the validated independent guardian. It is the sole journal
// writer; the parent session is frozen, and worker journal reads finish before
// this coordinator resumes reading/writing. Executes one fresh bound action.
int execute_display_driver_compensation_action(HANDLE parent, HANDLE job, HANDLE arm, HANDLE release,
    HANDLE lifecycle, HANDLE compensation, HANDLE topology, const std::vector<uintptr_t>& packages,
    const DisplayDriverCompensationState& expected, uint32_t index,
    DisplayDriverCompensationPhase action = DisplayDriverCompensationPhase::AdapterIntent);
int run_display_driver_compensation_worker(int argc, wchar_t** argv);
} // namespace chast
