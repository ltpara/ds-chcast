#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace chast {
// The runner confirms the entire supervised process tree has exited. Device
// effects are checked separately by confirm; a zero exit code is insufficient.
// This orders commands, but does not roll back a partially completed uninstall.
using VirtualDisplayDriverRunner = std::function<bool(const std::vector<std::wstring>&,
    uint32_t, uint32_t*, std::string*)>;
inline bool run_usbmmidd_driver_lifecycle(bool installing, const VirtualDisplayDriverRunner& run,
    const std::function<bool(std::string*)>& confirm, std::string* error) {
    if (error) error->clear();
    const auto command = [&](const std::vector<std::wstring>& args, uint32_t timeout, const char* name) {
        uint32_t code = 1;
        std::string detail;
        if (!run(args, timeout, &code, &detail)) {
            if (error) *error = std::string("deviceinstaller64 ") + name + ": " +
                (detail.empty() ? "process completion was not confirmed" : detail);
            return false;
        }
        if (code != 0) {
            if (error) *error = std::string("deviceinstaller64 ") + name + " exited with code " + std::to_string(code);
            return false;
        }
        return true;
    };
    if (installing) {
        if (!command({L"install", L"usbmmidd.inf", L"usbmmidd"}, 300000, "install")) return false;
    } else {
        if (!command({L"stop", L"usbmmidd"}, 120000, "stop")) return false;
        if (!command({L"remove", L"usbmmidd"}, 300000, "remove")) return false;
    }
    return confirm(error);
}
} // namespace chast
