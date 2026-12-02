#pragma once

#include "win/display_recovery_coordinator_journal.h"
#include "win/display_driver_recovery_reservation.h"

namespace chast {

// Protected, fixed-path CCOJ1 storage. Callers must retain the matching
// DisplayDriverRecoveryReservation for the full lifetime of the returned
// exclusive writer handle. These APIs persist and validate bytes only; they
// do not authenticate a human approval or authorize/execute a device action.
HANDLE create_display_recovery_coordinator_store(DisplayDriverRecoveryReservation& reservation,
    const std::vector<uint8_t>& canonical_plan_bytes, std::string* error);
HANDLE open_display_recovery_coordinator_store(DisplayDriverRecoveryReservation& reservation,
    std::string* error);
bool load_display_recovery_coordinator_store(DisplayDriverRecoveryReservation& reservation, HANDLE file,
    DisplayRecoveryCoordinatorJournal& journal, std::string* error);
bool append_display_recovery_coordinator_store(DisplayDriverRecoveryReservation& reservation, HANDLE file,
    DisplayRecoveryCoordinatorRecordKind kind, uint32_t action_id,
    const std::vector<uint8_t>& payload, std::string* error);

} // namespace chast
