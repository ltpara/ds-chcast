#pragma once
#include "win/display_driver_adapter_restore.h"

namespace chast {
// Internal synchronous backend for the supervised layout worker. The
// coordinator must retain package/journal/display capabilities and durably
// publish a fresh LayoutIntent. This function cannot establish those facts.
// Only existing original PnP outputs with their exact original CCD routes are
// eligible. No count-based creation, source reassignment or mode relaxation.
DisplayLayoutRestoreResult submit_display_driver_layout_restore(
    const DisplayDriverLifecycleState& original, const DisplayDriverCompensationState& intent,
    const DisplayCompensationObservationReader& revalidate, std::string* error);
// No output creation backend exists yet. A supervised OutputsIntent can only
// report that the complete original PnP outputs already exist; no display write.
DisplayLayoutRestoreResult inspect_display_driver_outputs_restore(
    const DisplayDriverLifecycleState& original, const DisplayDriverCompensationState& intent,
    const DisplayCompensationObservationReader& read, std::string* error);
// Read-only effects after independent drain proof. These functions do not
// write journals, grant execution authority or reinterpret a request result.
bool observe_display_driver_outputs_restored(const DisplayDriverLifecycleState& original,
    const DisplayDriverCompensationState& drained, const DisplayCompensationObservationReader& read,
    DisplayDriverCompensationObservation& accepted, std::string* error);
bool observe_display_driver_layout_restored(const DisplayDriverLifecycleState& original,
    const DisplayDriverCompensationState& drained, const DisplayCompensationObservationReader& read,
    DisplayDriverCompensationObservation& accepted, std::string* error);
bool observe_display_driver_rollback_restored(const DisplayDriverLifecycleState& original,
    const DisplayDriverCompensationState& confirmed, const DisplayCompensationObservationReader& read,
    DisplayDriverCompensationObservation& accepted, std::string* error);
} // namespace chast
