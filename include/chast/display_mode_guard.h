#pragma once
#include "chast/display_mode.h"

namespace chast {
std::unique_ptr<IDisplayModeGuard> make_display_mode_guard(
    const DisplayModeSnapshot& snapshot, std::string* error);
// Only inherited handles are accepted. The optional backend is for a separate
// test executable; the shipping helper always uses Win32.
int run_display_mode_guard(int argc, wchar_t** argv,
                           std::shared_ptr<IDisplayModeBackend> backend = {});
} // namespace chast
