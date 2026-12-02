#pragma once
#include "win/display_driver_compensation_store.h"
#include "win/display_recovery_semantics.h"
#include <array>
#include <memory>
#include <string>
#include <vector>

namespace chast {
// Exact IDs of the fixed per-user desktop journals selected for a read-only
// multi-transaction reservation. An empty ID means that journal must be absent.
struct DisplayDriverRecoverySelection {
    std::string topology_transaction_id;
    std::string persistent_mode_transaction_id;
};
enum class DisplayDriverRecoverySelectedTopologyClass {
    NotSelected,
    LegacyCvd5,
    Cvd6,
};
struct DisplayDriverRecoveryPersistentModeObservation {
    DisplayDriverRecoveryBinding binding;
    PersistentDisplayModeSemantics semantics;
    // Unique CPM1 monitor/adapter association in the uninstall-time CUT2.
    // This baseline map is available even when no CVD6 transaction is selected.
    DisplayRecoveryOutputMapping output_mapping;
    // The optional topology dependency is always identified by its exact
    // CDB1 binding. CVD5 is explicit because it cannot support a CVD6 cross-map.
    DisplayDriverRecoverySelectedTopologyClass selected_topology =
        DisplayDriverRecoverySelectedTopologyClass::NotSelected;
    DisplayDriverRecoveryBinding topology_binding;
    DisplayRecoveryTopologyMapping topology_mapping;
    DisplayRecoveryModeCandidateMatrix runtime_candidates;
    PersistentModeObservedPlanes observed;
    std::array<PersistentModePlaneObservationClass, 2> classification{
        PersistentModePlaneObservationClass::InvalidEvidence,
        PersistentModePlaneObservationClass::InvalidEvidence};
};

// Acquires and holds the exact CDL3/CDC3 source, selected CRI1/CRR1/CDB1
// dependencies and a private topology lease. This is deliberately a
// reservation/preflight only: it has no restore, approval, journal-write,
// helper-launch or finalization API. CCO1 and semantic ordering are still
// required before any coordinated action can be exposed.
class DisplayDriverRecoveryReservation {
public:
    ~DisplayDriverRecoveryReservation();
    DisplayDriverRecoveryReservation(const DisplayDriverRecoveryReservation&) = delete;
    DisplayDriverRecoveryReservation& operator=(const DisplayDriverRecoveryReservation&) = delete;

    static std::unique_ptr<DisplayDriverRecoveryReservation> prepare(
        const std::string& operation_id, const DisplayDriverRecoverySelection& selection,
        std::string* error);

    const DisplayDriverLifecycleState& lifecycle() const;
    const DisplayDriverCompensationState& compensation() const;
    const std::vector<DisplayDriverRecoveryBinding>& dependencies() const;
    bool active() const;
    // Reads only the explicitly selected, CDB1-bound CPM1 journal and, when
    // selected, its CDB1-bound topology dependency while this reservation
    // retains all source/dependency handles and the topology lease. It
    // publishes both mode planes and the optional CUT2/CVD6 cross-map
    // atomically. It never writes a mode or journal, chooses a disposition,
    // or authorizes a later action.
    bool observe_selected_persistent_mode(DisplayDriverRecoveryPersistentModeObservation& observation,
        std::string* error, std::shared_ptr<PersistentDisplayModeBackend> backend = {});

private:
    struct Impl;
    DisplayDriverRecoveryReservation();
    bool owns_dependency(HANDLE lifecycle, HANDLE compensation, HANDLE recovery,
        DisplayRecoveryKind kind, const std::string& operation_id,
        const std::string& transaction_id) const;
    bool owns_lifecycle(HANDLE lifecycle, const std::string& operation_id) const;
    friend HANDLE open_display_driver_compensation_store(const DisplayDriverRecoveryReservation& reservation,
        HANDLE lifecycle, const std::string& operation_id, std::string* error);
    friend bool validate_display_driver_recovery_binding(const DisplayDriverRecoveryReservation& reservation,
        HANDLE lifecycle, HANDLE compensation, HANDLE recovery, DisplayRecoveryKind kind,
        const std::string& operation_id, const std::string& decision_id,
        const std::string& recovery_transaction_id, bool allow_progress,
        DisplayDriverRecoveryBinding& binding, std::string* error);
    std::unique_ptr<Impl> impl_;
};
} // namespace chast
