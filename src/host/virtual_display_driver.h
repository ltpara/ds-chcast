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
    const auto command = [&](const std::vector<std::wstring>& args, uint32_t timeout, const char* name,
                             bool* effect_confirmed) {
        if (effect_confirmed) *effect_confirmed = false;
        uint32_t code = 1;
        std::string detail;
        if (!run(args, timeout, &code, &detail)) {
            if (error) *error = std::string("deviceinstaller64 ") + name + ": " +
                (detail.empty() ? "process completion was not confirmed" : detail);
            return false;
        }
        // A successful runner result means the supervised process tree drained
        // and the requested PnP effect was independently observed. Preserve
        // that fact even when deviceinstaller reports a nonzero exit code.
        if (effect_confirmed) *effect_confirmed = true;
        if (code != 0) {
            if (error) *error = std::string("deviceinstaller64 ") + name + " exited with code " + std::to_string(code);
            return false;
        }
        return true;
    };
    if (installing) {
        if (!command({L"install", L"usbmmidd.inf", L"usbmmidd"}, 300000, "install", nullptr)) return false;
    } else {
        bool stop_effect_confirmed = false;
        if (!command({L"stop", L"usbmmidd"}, 120000, "stop", &stop_effect_confirmed)) {
            if (error) {
                const std::string state_description = stop_effect_confirmed
                    ? "stop effect was confirmed but the command returned failure"
                    : "stop effect is not confirmed; the adapter may still be active, may have stopped, or may remain pending";
                *error = "uninstall incomplete: " + state_description + "; remove was not attempted. " + *error;
            }
            return false;
        }
        bool remove_effect_confirmed = false;
        if (!command({L"remove", L"usbmmidd"}, 300000, "remove", &remove_effect_confirmed)) {
            if (error) {
                const std::string step = remove_effect_confirmed
                    ? "uninstall effect was confirmed despite the remove command failure"
                    : "uninstall incomplete: stop was confirmed, but remove effect is not confirmed; "
                      "the driver may be stopped or partially removed. Keep any pending recovery record "
                      "and do not start another lifecycle while it remains pending";
                *error = step + ". " + *error;
            }
            return false;
        }
    }
    if (confirm(error)) return true;
    if (!installing && error && !error->empty())
        *error = "stop/remove commands completed, but final uninstall verification failed; "
            "the current driver state may have changed. " + *error;
    return false;
}
} // namespace chast
