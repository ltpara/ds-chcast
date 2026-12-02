#pragma once

#include "win/display_recovery_coordinator_journal.h"
#include "win/display_driver_recovery_reservation.h"

namespace chast {

// Protected, fixed-path CCOJ1 storage. Callers must retain the matching
// DisplayDriverRecoveryReservation for the full lifetime of the returned
// exclusive writer handle. These APIs persist and validate bytes only; they
// do not by themselves authenticate a human approval or execute a device action.
HANDLE create_display_recovery_coordinator_store(DisplayDriverRecoveryReservation& reservation,
    const std::vector<uint8_t>& canonical_plan_bytes, std::string* error);
HANDLE open_display_recovery_coordinator_store(DisplayDriverRecoveryReservation& reservation,
    std::string* error);
// Read-only open for operator review/approval. The returned handle holds the
// fixed pending file stable while its exact plan is revalidated against the
// reservation. It cannot append coordinator progress.
HANDLE open_display_recovery_coordinator_store_readonly(DisplayDriverRecoveryReservation& reservation,
    std::string* error);
bool load_display_recovery_coordinator_store(DisplayDriverRecoveryReservation& reservation, HANDLE file,
    DisplayRecoveryCoordinatorJournal& journal, std::string* error);
// Bootstrap only: reads the protected fixed pending file and decodes its
// canonical plan so callers can learn which exact source IDs to reserve.
// The result is untrusted until the caller acquires that reservation and
// reopens/revalidates the same plan with load_display_recovery_coordinator_store.
bool read_display_recovery_coordinator_plan_bootstrap(DisplayRecoveryCoordinatorPlan& plan,
    std::vector<uint8_t>& canonical_plan_bytes, std::string* error);
bool append_display_recovery_coordinator_store(DisplayDriverRecoveryReservation& reservation, HANDLE file,
    DisplayRecoveryCoordinatorRecordKind kind, uint32_t action_id,
    const std::vector<uint8_t>& payload, std::string* error);

} // namespace chast
