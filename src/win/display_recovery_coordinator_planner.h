#pragma once

#include "win/display_recovery_coordinator_store.h"

namespace chast {

struct DisplayRecoveryCoordinatorSourceChoice {
    DisplayRecoveryKind kind = DisplayRecoveryKind::Topology;
    std::string transaction_id;
    DisplayRecoveryCoordinatorDisposition disposition =
        DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget;
};

struct DisplayRecoveryCoordinatorModeChoice {
    // Choices are keyed to the exact CDB1-bound CPM1 transaction, not to a
    // display enumeration index supplied by the caller.
    std::string transaction_id;
    uint32_t plane = UINT32_MAX; // 0=runtime, 1=saved per-user registry mode.
    PersistentModeSemanticValue value;
};

struct DisplayRecoveryCoordinatorPlanRequest {
    // Complete canonical CUT2/CUT3 target selected explicitly by the caller.
    // It must equal an observed/current or source-recorded trusted snapshot.
    std::vector<uint8_t> target_layout;
    // Must name every dependency held by the reservation exactly once.
    std::vector<DisplayRecoveryCoordinatorSourceChoice> sources;
    // Must contain one explicit value for each plane of every selected CPM1.
    std::vector<DisplayRecoveryCoordinatorModeChoice> mode_targets;
};

// Builds an explicit CCO1 decision under a live joint reservation. CPM1
// runtime and saved values are double-sampled through the read-only backend;
// the selected complete CCD layout must be a known source/current snapshot.
// Missing or changed outputs are rejected because exact PnP recreation is not
// yet supported. This function never writes a device or publishes a plan.
bool build_display_recovery_coordinator_plan(
    DisplayDriverRecoveryReservation& reservation,
    const DisplayRecoveryCoordinatorPlanRequest& request,
    DisplayRecoveryCoordinatorPlan& plan,
    std::string* error,
    std::shared_ptr<PersistentDisplayModeBackend> mode_backend = {},
    const DisplayDriverRecoveryObservationHooks& hooks = {});

// Builds, revalidates, encodes, and atomically publishes the selected CCO1
// plan to the protected pending store. Publication grants no approval or
// execution capability; the separate review/approve flow remains required.
HANDLE publish_display_recovery_coordinator_plan(
    DisplayDriverRecoveryReservation& reservation,
    const DisplayRecoveryCoordinatorPlanRequest& request,
    DisplayRecoveryCoordinatorPlan& plan,
    std::string* error,
    std::shared_ptr<PersistentDisplayModeBackend> mode_backend = {},
    const DisplayDriverRecoveryObservationHooks& hooks = {});

} // namespace chast
