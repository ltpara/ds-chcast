#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "chast/virtual_display.h"
#include "win/display_change_lease.h"
#include <memory>
#include <string>

namespace chast {
struct PersistentModeIdentity {
    std::wstring monitor;
    LUID adapter{};
};
enum class PersistentModeRecoveryResult {
    Failed,
    Restored,
    Skipped,
    Unchanged,
    Retained,
};
class PersistentDisplayModeBackend {
public:
    virtual ~PersistentDisplayModeBackend() = default;
    virtual bool identity(const std::wstring& device, PersistentModeIdentity&, std::string* error) = 0;
    virtual bool query(const std::wstring& device, DWORD index, DEVMODEW&, std::string* error) = 0;
    virtual LONG change(const std::wstring& device, const DEVMODEW&, DWORD flags) = 0;
};
// Persistent preparation owns only size/rate/depth. Runtime and saved modes
// are separate baselines; no write may move or rotate the operator's display.
// The optional backend/helper are used only by the isolated process harness.
bool set_persistent_display_mode(const std::wstring& device, const VirtualDisplayMode& wanted,
    const DisplayChangeLease& owner, std::string* error,
    std::shared_ptr<PersistentDisplayModeBackend> backend = {}, const std::wstring& helper = {});
int run_persistent_display_mode_guard(int argc, wchar_t** argv,
    std::shared_ptr<PersistentDisplayModeBackend> backend = {});
PersistentModeRecoveryResult recover_persistent_display_mode_state(std::string* error);
PersistentModeRecoveryResult recover_persistent_display_mode_state_at(const std::wstring& path,
    std::string* error, std::shared_ptr<PersistentDisplayModeBackend> backend = {});
} // namespace chast
