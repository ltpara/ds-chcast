#pragma once

#include "win/display_recovery_coordinator_store.h"

namespace chast {

struct DisplayRecoveryCoordinatorReview {
    DisplayRecoveryCoordinatorPlan plan;
    std::array<uint8_t, 32> canonical_plan_sha256{};
    std::string canonical_plan_sha256_hex;
};

struct DisplayRecoveryCoordinatorApproval {
    std::string operation_id;
    std::string source_decision_id;
    std::string decision_id;
    std::string administrator_sid;
    std::string approved_at_utc;
    DisplayUninstallDesktopContext context;
    std::array<uint8_t, 32> canonical_plan_sha256{};
};

// Produces read-only review data from a validated pending store. The hash is
// over the exact canonical CCO1 bytes and is the value the operator must
// explicitly confirm before an immutable CCOA1 approval can be recorded.
bool review_display_recovery_coordinator_plan(DisplayDriverRecoveryReservation& reservation,
    HANDLE store, DisplayRecoveryCoordinatorReview& review, std::string* error);

// Records an elevated administrator's explicit confirmation of the complete
// CCO1 SHA-256. The actual SID, logon context and timestamp come from Windows,
// never from the plan's claimed administrator fields.
bool approve_display_recovery_coordinator_plan(DisplayDriverRecoveryReservation& reservation,
    HANDLE store, const std::string& confirmed_plan_sha256_hex,
    DisplayRecoveryCoordinatorApproval& approval, std::string* error);

// Revalidates CCOA1 against the exact pending plan and current linked-token
// context. This is evidence of an explicit approval, not a device capability.
bool validate_display_recovery_coordinator_approval(DisplayDriverRecoveryReservation& reservation,
    HANDLE store, DisplayRecoveryCoordinatorApproval& approval, std::string* error);

// End-user entry points. They discover dependency IDs from the protected
// pending plan, acquire the exact joint reservation, reopen the pending file
// read-only, and reject any plan change between bootstrap and validation.
bool review_pending_display_recovery_coordinator_plan(
    DisplayRecoveryCoordinatorReview& review, std::string* error);
bool approve_pending_display_recovery_coordinator_plan(
    const std::string& confirmed_plan_sha256_hex,
    DisplayRecoveryCoordinatorApproval& approval, std::string* error);

} // namespace chast
