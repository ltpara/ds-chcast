#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "chast/virtual_display.h"
#include "win/display_change_lease.h"
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace chast {
struct PersistentModeIdentity {
    std::wstring monitor;
    LUID adapter{};
};
// Canonical, read-only projection of the fields compared by CPM1 recovery.
// It contains no OS handles and cannot authorize or perform a display change.
struct PersistentModeSemanticValue {
    uint32_t fields = 0;
    DWORD width = 0, height = 0, refresh_hz = 0, bits_per_pixel = 0;
    LONG position_x = 0, position_y = 0;
    DWORD orientation = 0, display_flags = 0, fixed_output = 0;
    bool operator==(const PersistentModeSemanticValue&) const = default;
};
struct PersistentDisplayModeSemantics {
    std::wstring device;
    // This is the monitor device-interface path returned with
    // EDD_GET_DEVICE_INTERFACE_NAME, not a PnP instance ID. Resolve it through
    // SetupAPI before treating it as an instance identity.
    std::wstring monitor;
    LUID adapter{};
    // Plane 0 is runtime mode; plane 1 is the saved per-user registry mode.
    std::array<PersistentModeSemanticValue, 2> original{};
    std::array<PersistentModeSemanticValue, 2> wanted{};
    uint32_t write_intent_mask = 0, skipped_mask = 0, restored_mask = 0;
    int32_t outcome = 0;
    bool retained = false;
};
struct PersistentModeObservedPlanes {
    // Plane 0 is live runtime mode; plane 1 is the saved per-user mode.
    // Values are published only after two identical, identity-bracketed reads.
    std::array<PersistentModeSemanticValue, 2> planes{};
};
class PersistentDisplayModeBackend;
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
enum class PersistentModePlaneWriteResult { Failed, Rejected, AlreadyTarget, Submitted };
// Pure DPM1 payload decoder for semantic comparison. It does not authenticate
// CRI1/CRR1/CDB1, open a journal, observe the desktop, acquire a lease, or grant
// execution rights. Callers must validate those bindings separately.
bool decode_persistent_display_mode_semantics(const std::vector<uint8_t>& payload,
    PersistentDisplayModeSemantics& semantics, std::string* error);
// Read-only observation of both CPM1 mode planes. The monitor interface and
// adapter identity are checked before/after two complete samples; any failure,
// identity change or unstable value clears the result. This is evidence only,
// not an approval, display lease, journal binding or write capability. Callers
// coordinating recovery must retain the relevant journal handles and display
// reservation for the entire observation and must revalidate before any later action.
bool observe_persistent_display_mode_planes(const PersistentDisplayModeSemantics& semantics,
    PersistentModeObservedPlanes& observed, std::string* error,
    std::shared_ptr<PersistentDisplayModeBackend> backend = {});
// Applies one approved mode plane only when a stable, identity-bracketed
// observation still equals the recorded precondition. The Windows request
// contains only size/rate/depth fields; position and orientation are verified
// but never written. Saved settings use UPDATEREGISTRY|NORESET.
bool conditionally_write_persistent_display_mode_plane(
    const PersistentDisplayModeSemantics& semantics, uint32_t plane,
    const PersistentModeSemanticValue& precondition,
    const PersistentModeSemanticValue& target,
    PersistentModePlaneWriteResult& result, LONG* change_status,
    std::string* error, std::shared_ptr<PersistentDisplayModeBackend> backend = {});
// Persistent preparation owns only size/rate/depth. Runtime and saved modes
// are separate baselines; no write may move or rotate the operator's display.
// The optional backend/helper are used only by the isolated process harness.
bool set_persistent_display_mode(const std::wstring& device, const VirtualDisplayMode& wanted,
    const DisplayChangeLease& owner, std::string* error,
    std::shared_ptr<PersistentDisplayModeBackend> backend = {}, const std::wstring& helper = {});
int run_persistent_display_mode_guard(int argc, wchar_t** argv,
    std::shared_ptr<PersistentDisplayModeBackend> backend = {});
PersistentModeRecoveryResult recover_persistent_display_mode_state(std::string* error);
// Metadata-only coordination; unresolved or torn records remain pending.
PersistentModeRecoveryResult finish_completed_persistent_display_mode_recovery(std::string* error);
PersistentModeRecoveryResult recover_persistent_display_mode_state_at(const std::wstring& path,
    std::string* error, std::shared_ptr<PersistentDisplayModeBackend> backend = {}, bool terminal_only = false);
} // namespace chast
