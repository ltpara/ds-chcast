#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "win/display_change_lease.h"
#include <cstdint>
#include "chast/virtual_display.h"
#include "win/display_driver_effect.h"

namespace chast {
// Runs a verified installer in a job assigned during process creation. A
// sibling guardian retains package locks and exclusion until all descendants
// exit, including after caller death or a timeout. The guardian itself does
// not write display settings or run additional driver commands. When a growth
// baseline is supplied, it publishes execution evidence into the outer
// topology guardian's direction-specific change journal; process completion
// alone never settles an enableidd effect.
// A driver-effect request retains locks and exclusion after process drain
// until its independent PnP/devnode confirmation, including after caller exit.
bool run_display_installer(const std::wstring& executable, const std::vector<std::wstring>& arguments,
    const std::wstring& directory, DWORD timeout_ms, DWORD* exit_code, std::string* error,
    const DisplayChangeLease& owner, const std::vector<uintptr_t>& package_handles,
    const std::wstring& helper = {}, const VirtualDisplayProbe* growth_before = nullptr,
    const DisplayDriverEffectRequest* driver_effect = nullptr, bool growth_adding = true);
int run_display_installer_guard(int argc, wchar_t** argv);
} // namespace chast
