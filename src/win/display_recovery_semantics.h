#pragma once

#include "win/display_privacy_recovery_semantics.h"
#include "win/display_uninstall_topology.h"
#include "win/persistent_display_mode.h"
#include <cstddef>

namespace chast {
enum class DisplayRecoveryOutputMappingClass {
    EvidenceMissing,
    ModeOutputMissingFromUninstallBaseline,
    Ambiguous,
    IdentityConflict,
    // CUT2 identity is unique, but the output is absent from all CVD6 states.
    NotPresentInTopologyTransaction,
    // CUT2 identity is unique; no CVD6 evidence was required or considered.
    UniqueBaselineMatch,
    // The unique CUT2 identity also occurs consistently in CVD6 evidence.
    UniqueOutputMatch,
};
struct DisplayRecoveryOutputMapping {
    DisplayRecoveryOutputMappingClass classification = DisplayRecoveryOutputMappingClass::EvidenceMissing;
    size_t uninstall_output_index = static_cast<size_t>(-1);
    std::wstring monitor_instance;
    // Exact CCD target tuple from CUT2. It is identity evidence only; it does
    // not establish that this target exists in any selected CVD6 snapshot.
    LUID target_adapter{};
    UINT target_id = 0;
};
enum class DisplayRecoveryModeCompatibilityClass {
    InvalidEvidence,
    IdentityConflict,
    Conflict,
    Compatible,
    InsufficientEvidence,
};
enum DisplayRecoveryModeField : uint32_t {
    DisplayRecoveryModeWidth = 1u << 0,
    DisplayRecoveryModeHeight = 1u << 1,
    DisplayRecoveryModePixelFormat = 1u << 2,
    DisplayRecoveryModeRefresh = 1u << 3,
};
struct DisplayRecoveryModeCompatibility {
    DisplayRecoveryModeCompatibilityClass classification = DisplayRecoveryModeCompatibilityClass::InvalidEvidence;
    uint32_t conflicting_fields = 0;
    uint32_t unverified_fields = 0;
};
enum class PersistentModePlaneObservationClass {
    InvalidEvidence,
    MatchesOriginalAndWanted,
    MatchesOriginal,
    MatchesWanted,
    MatchesNeither,
};
enum class DisplayRecoveryTopologyMappingClass {
    EvidenceMissing,
    Complete,
    OutputMissingFromUninstallBaseline,
    Ambiguous,
    IdentityConflict,
};
struct DisplayRecoveryTopologyOutputBinding {
    size_t recovery_output_index = static_cast<size_t>(-1);
    size_t uninstall_output_index = static_cast<size_t>(-1);
    std::wstring monitor_interface;
    std::wstring monitor_instance;
    LUID target_adapter{};
    UINT target_id = 0;
    LUID recovery_source_adapter{};
    UINT recovery_source_id = 0;
    LUID uninstall_source_adapter{};
    UINT uninstall_source_id = 0;
};
struct DisplayRecoveryTopologyMapping {
    DisplayRecoveryTopologyMappingClass classification = DisplayRecoveryTopologyMappingClass::EvidenceMissing;
    // 0=original, 1=selected expected, 2=selected pending; UINT32_MAX when no
    // CVD6 snapshot could be decoded. Partial bindings are never published.
    uint32_t failed_snapshot = UINT32_MAX;
    size_t failed_output_index = static_cast<size_t>(-1);
    bool has_pending = false;
    std::vector<DisplayRecoveryTopologyOutputBinding> original;
    std::vector<DisplayRecoveryTopologyOutputBinding> expected;
    std::vector<DisplayRecoveryTopologyOutputBinding> pending;
};
enum class DisplayRecoveryModeCandidateKind {
    UninstallBaseline,
    TopologyOriginal,
    TopologyExpected,
    TopologyPending,
};
struct DisplayRecoveryModeCandidate {
    DisplayRecoveryModeCandidateKind kind = DisplayRecoveryModeCandidateKind::UninstallBaseline;
    bool output_present = false;
    size_t candidate_output_index = static_cast<size_t>(-1);
    // Meaningful only when output_present is true. This is a per-output mode
    // comparison, not proof that the whole candidate layout is a final target.
    DisplayRecoveryModeCompatibility compatibility;
};
struct DisplayRecoveryModeCandidateMatrix {
    DisplayRecoveryOutputMapping output_mapping;
    DisplayRecoveryTopologyMapping topology_mapping;
    // True when CUT2 plus every applicable CVD6 candidate were mapped and
    // represented. It does not imply that any candidate is conflict-free or
    // selected for recovery.
    bool mapping_complete = false;
    std::vector<DisplayRecoveryModeCandidate> candidates;
};

// Maps a CPM1 monitor interface + adapter LUID to exactly one output in the
// immutable CUT2 baseline. This is independent of whether a CVD6 transaction
// was selected; it does not choose a target state or authorize recovery.
DisplayRecoveryOutputMapping map_persistent_mode_output_to_uninstall(
    const PersistentDisplayModeSemantics& mode,
    const DisplayUninstallTopology& uninstall);
// Extends the CUT2 identity map by checking for interface/target conflicts in
// every CVD6 original/expected/pending snapshot. Absence from all CVD6 states
// is reported separately from a failed CUT2 identity map.
DisplayRecoveryOutputMapping map_persistent_mode_output(
    const PersistentDisplayModeSemantics& mode,
    const DisplayUninstallTopology& uninstall,
    const DisplayPrivacyRecoverySemantics& topology);
// Requires every output in CVD6 original/expected/pending to map to one exact
// CUT2 interface + target tuple. A partial output map is reported only as a
// failure classification/index; no successful subset escapes in the result.
DisplayRecoveryTopologyMapping map_display_privacy_topology_to_uninstall(
    const DisplayUninstallTopology& uninstall,
    const DisplayPrivacyRecoverySemantics& topology);
// Produces a read-only per-output mode comparison for CUT2 and every CVD6
// original/expected/pending candidate. A failed identity map publishes no
// candidate rows. Missing from a particular CVD6 candidate is reported as
// output_present=false; no candidate is preferred or authorized.
DisplayRecoveryModeCandidateMatrix assess_persistent_runtime_mode_candidates(
    const PersistentDisplayModeSemantics& mode,
    const DisplayUninstallTopology& uninstall,
    const DisplayPrivacyRecoverySemantics& topology);

// Classifies one independently observed CPM1 mode plane against that plane's
// recorded original/wanted values. Plane 0 is runtime; plane 1 is the saved
// per-user registry mode and must not be inferred from CCD layout. This is
// evidence only: it does not query Windows or authorize a write/recovery.
PersistentModePlaneObservationClass assess_persistent_mode_plane_observation(
    const PersistentDisplayModeSemantics& mode, uint32_t plane,
    const PersistentModeSemanticValue& observed);

// Compares only the fields CPM1 actually owns (width, height, pixel format,
// refresh) against one CCD output. It rechecks the unique CUT2 mapping and the
// candidate interface/target tuple before comparing modes. Position/orientation
// are not CPM1 targets because persistent-mode writes never set them.
// Fractional or internally inconsistent CCD refresh evidence is not rounded.
DisplayRecoveryModeCompatibility assess_persistent_runtime_mode_compatibility(
    const PersistentDisplayModeSemantics& mode,
    const DisplayUninstallTopology& uninstall,
    const DisplayRecoveryOutputMapping& mapping,
    const std::wstring& target_monitor_interface,
    const DISPLAYCONFIG_PATH_INFO& path,
    const std::vector<DISPLAYCONFIG_MODE_INFO>& modes);
} // namespace chast
