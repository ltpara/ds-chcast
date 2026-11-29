#pragma once
#include "win/display_driver_compensation_store.h"
#include <memory>

namespace chast {
enum class DisplayCompensationGuardWait { Pending, Released, Failed };
// Internal resource custodian with an explicitly armed single-action mode.
// Ready proves only resource validation, not device effects. Custody mode
// never writes the journal; execution confirms only its bound adapter, output
// or layout stage after drain and fresh effects. No mode completes rollback.
// Parent-side supervision retains a second set of resources even after this
// object is dropped; helper loss terminates workers and waits for their drain.
class DisplayDriverCompensationGuard {
public:
    ~DisplayDriverCompensationGuard();
    DisplayDriverCompensationGuard(const DisplayDriverCompensationGuard&) = delete;
    DisplayDriverCompensationGuard& operator=(const DisplayDriverCompensationGuard&) = delete;
    static std::unique_ptr<DisplayDriverCompensationGuard> start(HANDLE lifecycle, HANDLE compensation,
        HANDLE topology, const std::vector<uintptr_t>& package_handles,
        const DisplayDriverCompensationState& record, std::string* error, const std::wstring& helper = {},
        uint32_t restore_adapter = UINT32_MAX,
        DisplayDriverCompensationPhase restore_desktop = DisplayDriverCompensationPhase::Authorized);
    bool ready() const;
    // Custody mode only: valid before release while ready(). Execution mode
    // keeps job ownership inside its independent coordinator and returns null.
    HANDLE job() const;
    DWORD process_id() const;
    // Released means custody ended cleanly; in execution mode it also means
    // this action reached its durable Confirmed stage, never full rollback.
    // Pending is a caller timeout, not cancellation; Failed may follow a
    // device effect and must not be used as permission to repeat the action.
    DisplayCompensationGuardWait release_and_wait(DWORD timeout_ms, std::string* error);
private:
    DisplayDriverCompensationGuard();
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
int run_display_driver_compensation_guard(int argc, wchar_t** argv);
} // namespace chast
