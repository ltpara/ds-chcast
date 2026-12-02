#pragma once

#include "win/display_recovery_coordinator_approval.h"

namespace chast {

struct DisplayRecoveryCoordinatorVerificationResult {
    uint32_t verified_actions = 0;
    uint32_t total_actions = 0;
    bool complete = false;
    bool sources_remain_pending = true;
};

// Executes only read-only VerifyLayout/VerifyRuntimeMode/VerifySavedMode
// actions from an exactly approved CCO1 plan. Each action has two independent
// observation rounds recorded as ObservationReceipt and EffectConfirmed. Any plan
// containing a device-write or PnP-recreation action is rejected.
bool verify_display_recovery_coordinator_plan_readonly(
    DisplayDriverRecoveryReservation& reservation, HANDLE store,
    DisplayRecoveryCoordinatorVerificationResult& result, std::string* error,
    std::shared_ptr<PersistentDisplayModeBackend> mode_backend = {},
    const DisplayDriverRecoveryObservationHooks& hooks = {});

// Operator entry point: bootstrap the immutable pending CCO1, reserve its
// exact sources, reopen the writable journal and run the read-only verifier.
bool verify_pending_display_recovery_coordinator_plan_readonly(
    DisplayRecoveryCoordinatorVerificationResult& result, std::string* error);

} // namespace chast
