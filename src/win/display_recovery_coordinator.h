#pragma once

#include "win/display_driver_compensation_store.h"
#include "win/persistent_display_mode.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace chast {

constexpr uint32_t kDisplayRecoveryCoordinatorMaxSources = 8;
constexpr uint32_t kDisplayRecoveryCoordinatorMaxActions = 128;
constexpr uint32_t kDisplayRecoveryCoordinatorMaxModeTargets = 64;
constexpr size_t kDisplayRecoveryCoordinatorMaxDecisionBytes = 1024 * 1024;

enum class DisplayRecoveryCoordinatorDisposition : uint32_t {
    RestoreToSelectedTarget = 1,
    PreserveObservedValue = 2,
};

enum class DisplayRecoveryCoordinatorActionKind : uint32_t {
    EnsureOriginalAdapters = 1,
    RecreateExactOutputs = 2,
    RestoreLayout = 3,
    RestoreRuntimeMode = 4,
    RestoreSavedMode = 5,
    VerifyLayout = 6,
    VerifyRuntimeMode = 7,
    VerifySavedMode = 8,
};

struct DisplayRecoveryCoordinatorModeTarget {
    uint32_t output_index = UINT32_MAX;
    uint32_t plane = UINT32_MAX; // 0=runtime, 1=saved per-user registry mode.
    std::wstring monitor_interface;
    std::wstring monitor_instance;
    LUID target_adapter{};
    UINT target_id = 0;
    PersistentModeSemanticValue value;
};

struct DisplayRecoveryCoordinatorSource {
    DisplayDriverRecoveryBinding binding;
    DisplayRecoveryCoordinatorDisposition disposition =
        DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget;
    // Set only for CPM1. It ties both explicit mode-plane targets to the
    // uniquely mapped output selected from the CDB1-bound source journal.
    uint32_t output_index = UINT32_MAX;
    std::wstring monitor_interface;
    std::wstring monitor_instance;
    LUID target_adapter{};
    UINT target_id = 0;
};

struct DisplayRecoveryCoordinatorAction {
    uint32_t id = 0; // One-based and strictly increasing in DAG order.
    DisplayRecoveryCoordinatorActionKind kind =
        DisplayRecoveryCoordinatorActionKind::VerifyLayout;
    uint32_t source_index = UINT32_MAX; // UINT32_MAX means CDL3 baseline.
    uint32_t mode_target_index = UINT32_MAX; // Index into plan.mode_targets for mode-plane actions.
    std::vector<uint32_t> predecessors;
    std::array<uint8_t, 32> target_sha256{};
};

// CCO1 v1 is an unapproved plan payload. It records a complete CCD target,
// both CPM1 planes for every selected mode transaction, a disposition for
// every bound source journal, and a topologically ordered action DAG.
// claimed_administrator_sid/claimed_approved_at_utc are untrusted claims:
// this codec cannot authenticate either claim or the person who made it.
struct DisplayRecoveryCoordinatorPlan {
    std::string operation_id;
    std::string source_decision_id; // Original CDC3 administrator decision.
    std::string decision_id; // Claimed new CCO1 decision ID; not authenticated here.
    std::string claimed_administrator_sid;
    std::string claimed_approved_at_utc;
    std::vector<uint8_t> target_layout; // Canonical CUT2/CUT3 topology payload.
    std::vector<DisplayRecoveryCoordinatorModeTarget> mode_targets;
    std::vector<DisplayRecoveryCoordinatorSource> sources;
    std::vector<DisplayRecoveryCoordinatorAction> actions;
    std::array<uint8_t, 32> target_sha256{};
};

// Computes the canonical target hash and copies it to each action. "Seal" is
// only target-integrity bookkeeping: it is not a signature, approval, durable
// decision, or execution authorization. The SHA-256 checksum on encoded bytes
// detects accidental corruption only. Before any effect, a separate protected
// administrator-authenticated decision store must bind the exact canonical
// encoded plan bytes and verify the actor's approval. This codec has no API that
// grants authorization or executes actions.
bool seal_display_recovery_coordinator_plan(DisplayRecoveryCoordinatorPlan& plan,
    std::string* error);
bool validate_display_recovery_coordinator_plan(const DisplayRecoveryCoordinatorPlan& plan,
    std::string* error);
bool encode_display_recovery_coordinator_plan(const DisplayRecoveryCoordinatorPlan& plan,
    std::vector<uint8_t>& bytes, std::string* error);
bool decode_display_recovery_coordinator_plan(const std::vector<uint8_t>& bytes,
    DisplayRecoveryCoordinatorPlan& plan, std::string* error);

} // namespace chast
