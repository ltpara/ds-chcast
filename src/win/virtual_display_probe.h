#pragma once
#include "chast/virtual_display.h"
#include <functional>

namespace chast {
// Internal Windows device scan; the public probe checks platform support first.
// Counts and instance lists are published only after the whole scan succeeds.
VirtualDisplayProbe scan_virtual_display_devices();
bool virtual_display_instances_active(const std::vector<std::wstring>& instances, std::string* error);
bool virtual_display_instances_inactive(const std::vector<std::wstring>& instances, std::string* error);
bool virtual_display_adapters_stopped(const std::vector<std::wstring>& instances, std::string* error);
bool usable_virtual_display_probe(const VirtualDisplayProbe& probe, std::string* error);
bool same_virtual_display_inventory(const VirtualDisplayProbe& before, const VirtualDisplayProbe& after);
bool verify_virtual_display_step(const VirtualDisplayProbe& before, const VirtualDisplayProbe& after,
                                bool adding, std::string* error);
// Return the exact accepted observation, never perform an unchecked second
// scan after a successful wait. The optional clock/sleep/read seams are used
// by the isolated tests; production uses the system probe and clock.
bool wait_for_virtual_display_probe(const std::function<bool(const VirtualDisplayProbe&)>& predicate,
    uint32_t timeout_ms, std::string* error, VirtualDisplayProbe* accepted = nullptr,
    const std::function<VirtualDisplayProbe()>& read = {},
    const std::function<uint64_t()>& now = {}, const std::function<void()>& pause = {});
} // namespace chast
