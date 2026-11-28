#pragma once
#include "chast/display_mode_guard.h"

namespace chast {
// Shared launcher with an explicit executable for isolated process tests.
// Product callers use make_display_mode_guard's fixed sibling executable.
std::unique_ptr<IDisplayModeGuard> start_display_mode_guard(
    const DisplayModeSnapshot&, const std::wstring& executable, std::string* error);
} // namespace chast
