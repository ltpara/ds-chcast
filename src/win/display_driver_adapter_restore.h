#pragma once
#include "win/display_driver_compensation_store.h"
#include <functional>

namespace chast {
using DisplayCompensationObservationReader = std::function<bool(DisplayDriverCompensationObservation&, std::string*)>;
// Internal device backend for the supervised compensation worker. The caller
// must own the original journals, verified package and display reservation,
// publish this fresh AdapterIntent before entry, and never replay an old intent.
// revalidate collects current complete evidence under those resources. This
// synchronous function can block in an installer and must run in a Job worker.
// Every result describes submission only, never AdapterConfirmed or rollback.
DisplayAdapterRestoreResult submit_display_driver_adapter_restore(
    const DisplayDriverLifecycleState& original, const DisplayDriverCompensationState& intent,
    const DisplayCompensationObservationReader& revalidate, std::string* error);
// Read-only effect verification after an independently proven process-tree
// drain. Requires the matching AdapterDrained record; neither writes its next
// phase nor interprets process exit or request success as a device effect.
bool observe_display_driver_adapter_restored(const DisplayDriverLifecycleState& original,
    const DisplayDriverCompensationState& drained, const DisplayCompensationObservationReader& read,
    DisplayDriverCompensationObservation& accepted, std::string* error);
} // namespace chast
