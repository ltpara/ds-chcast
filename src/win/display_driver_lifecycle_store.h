#pragma once
#include "win/display_driver_effect.h"
#include "win/display_driver_pending.h"
#include "win/display_growth.h"
#include "win/display_uninstall_topology.h"

namespace chast {
enum class DisplayDriverLifecyclePhase : UINT {
    StopIntent = 1,
    StopConfirmed = 2,
    RemoveIntent = 3,
    RemoveConfirmed = 4,
    Abandoned = 5,
};

struct DisplayDriverLifecycleAcknowledgment {
    std::string decision_id;
    std::string actor_sid;
    std::string acknowledged_at;
};

struct DisplayDriverRestoreBaseline {
    std::vector<VirtualDisplayAdapterRuntime> adapters;
    std::string package_sha256;
    std::string ownership_json;
    // CUT3 contains the original active layout, exact CCD/PnP association,
    // boot context and linked UAC token IDs, bound to this lifecycle's operation
    // ID by CDL3 frames. CUT1/CUT2 remain readable; only CUT2 has boot evidence.
    std::vector<uint8_t> topology;
};
using DisplayDriverRuntimeReader = std::function<bool(const std::vector<std::wstring>&,
    std::vector<VirtualDisplayAdapterRuntime>&, std::string*)>;
// Reads only. Requires stable inventories, runtime states and owned-package
// identity before publishing any baseline. Injected readers are for isolation.
bool capture_display_driver_restore_baseline(const std::string& verified_package_sha256,
    VirtualDisplayProbe& inventory, DisplayDriverRestoreBaseline& baseline, std::string* error,
    const std::function<VirtualDisplayProbe()>& read = {},
    const DisplayDriverRuntimeReader& runtime = {},
    const std::function<bool(VirtualDisplayInstallRecord*)>& ownership = {},
    const DisplayUninstallTopologyReader& topology = {});

struct DisplayDriverLifecycleState {
    std::string operation_id;
    DisplayDriverLifecyclePhase phase = DisplayDriverLifecyclePhase::StopIntent;
    VirtualDisplayProbe baseline;
    VirtualDisplayProbe observed;
    DisplayDriverLifecycleAcknowledgment acknowledgment;
    bool has_acknowledgment = false;
    bool has_restore_baseline = false;
    DisplayDriverRestoreBaseline restore_baseline;
};

enum class DisplayDriverCompensationClass {
    InsufficientBaseline, PendingCommand, IdentityConflict, PartialRemoval,
    DriverRemoved, AdapterRestoreRequired, OutputRestoreRequired, LayoutVerificationRequired,
    PendingDesktopRecovery,
};
struct DisplayDriverCompensationAssessment {
    DisplayDriverCompensationClass classification = DisplayDriverCompensationClass::InsufficientBaseline;
    std::vector<std::wstring> stopped_originally_running;
    std::string detail;
    DisplayUninstallDesktopAssessment desktop;
};
// Pure read-only classification. This is not a capability or an executable
// recovery plan; callers must independently authorize any later side effects.
DisplayDriverCompensationAssessment assess_display_driver_compensation(
    const DisplayDriverLifecycleState& state, bool command_pending,
    const VirtualDisplayProbe& current, const std::vector<VirtualDisplayAdapterRuntime>& runtime,
    const std::string& verified_package_sha256, const VirtualDisplayInstallRecord& ownership,
    const std::vector<uint8_t>& current_topology = {});

const char* display_driver_compensation_class_name(DisplayDriverCompensationClass classification);
// Opens only existing trusted records and holds the transaction gate and an
// immutable journal view while collecting stable observations. Package handles
// stay locked until the assessment is complete. No records or devices change;
// a successful read is not permission to execute compensation.
bool diagnose_display_driver_lifecycle_store(const std::wstring& path,
    DisplayDriverCompensationAssessment& assessment, std::string* error,
    const std::function<VirtualDisplayProbe()>& read = {},
    const DisplayDriverRuntimeReader& runtime = {},
    const std::function<bool(VirtualDisplayInstallRecord*)>& ownership = {},
    const std::function<bool(std::string*, std::string*)>& package = {},
    const DisplayUninstallTopologyReader& topology = {},
    const std::function<bool(std::string*)>& desktop_recovery_idle = {},
    std::string* operation_id = nullptr);

std::string new_display_driver_lifecycle_id(std::string* error);
HANDLE create_display_driver_lifecycle_store(const std::wstring& path, const std::string& operation_id,
    const VirtualDisplayProbe& baseline, std::string* error,
    const DisplayDriverRestoreBaseline* restore_baseline = nullptr);
HANDLE open_display_driver_lifecycle_store(const std::wstring& path, const std::string& operation_id,
    std::string* error);
bool load_display_driver_lifecycle_store(HANDLE file, DisplayDriverLifecycleState& out, std::string* error);
bool validate_display_driver_lifecycle_capability(HANDLE file, const std::string& operation_id,
    DisplayDriverAction action, std::string* error);
// Read-only verification for recovery/guardian code that must prove a command
// journal still names the pending lifecycle without acquiring its write handle.
bool validate_display_driver_lifecycle_reference(const std::wstring& path,
    const std::string& operation_id, DisplayDriverAction action, std::string* error);
bool append_display_driver_lifecycle_store(HANDLE file, DisplayDriverLifecyclePhase phase,
    const VirtualDisplayProbe& observed, std::string* error,
    const DisplayDriverLifecycleAcknowledgment* acknowledgment = nullptr);
bool retire_display_driver_lifecycle_store(HANDLE file, std::string* error);

// Completes an already-removed uninstall from stable complete observations, or
// requires an explicit audited administrator choice to abandon a partial one.
// A late stop also requires the original adapters' devnodes to be stopped;
// a zero-monitor inventory alone is not evidence of a completed stop.
// It never starts, stops, removes, or reinstalls the driver.
bool recover_display_driver_lifecycle_store(const std::wstring& path, std::string* error,
    bool acknowledge_abandoned = false,
    const std::function<VirtualDisplayProbe()>& read = {},
    DisplayDriverLifecycleAcknowledgment* acknowledgment = nullptr,
    const std::function<bool(const std::vector<std::wstring>&, std::string*)>& stopped = {});
} // namespace chast
