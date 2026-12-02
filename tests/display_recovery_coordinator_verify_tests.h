#include "win/display_recovery_coordinator_verify.h"
#include <algorithm>

void display_recovery_coordinator_verify_tests() {
    using Disposition = chast::DisplayRecoveryCoordinatorDisposition;
    CompensationBindingFixture fixture(4401);
    bind_both_recovery_dependencies(fixture);
    auto& source = fixture.prepared.source;
    const auto baseline = source.baseline.topology;
    release_binding_fixture_handles(fixture);
    const chast::DisplayDriverRecoverySelection selection{
        fixture.topology_reference.identity.transaction_id,
        fixture.mode_reference.identity.transaction_id};
    auto reservation = chast::DisplayDriverRecoveryReservation::prepare(
        source.operation, selection, &source.error);
    require(reservation != nullptr, "reserve exact sources for approved read-only CCO1 verification");
    if (!reservation) return;

    chast::DisplayDriverRecoveryObservationHooks hooks;
    unsigned topology_reads = 0;
    bool interrupt_after_receipt = true;
    hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) {
        ++topology_reads;
        if (interrupt_after_receipt && topology_reads == 3) return false;
        bytes = baseline;
        return true;
    };
    hooks.desktop_ready = [](const chast::DisplayUninstallDesktopContext&, std::string*) { return true; };
    auto backend_state = std::make_shared<ReservationModeBackendState>();
    backend_state->runtime = reservation_mode_fixture_mode(1920, 1080, 0);
    backend_state->saved = reservation_mode_fixture_mode(1600, 900, -1600);
    auto backend = std::make_shared<ReservationModeBackend>(backend_state);
    auto request = planner_request(fixture.topology_reference.identity.transaction_id,
        fixture.mode_reference.identity.transaction_id, baseline,
        Disposition::PreserveObservedValue, Disposition::PreserveObservedValue,
        planner_mode_value(1920, 1080, 0), planner_mode_value(1600, 900, -1600));
    chast::DisplayRecoveryCoordinatorPlan plan;
    std::string error;
    require(chast::build_display_recovery_coordinator_plan(*reservation, request, plan,
            &error, backend, hooks) &&
        std::all_of(plan.actions.begin(), plan.actions.end(), [](const auto& action) {
            return action.kind == chast::DisplayRecoveryCoordinatorActionKind::VerifyLayout ||
                action.kind == chast::DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode ||
                action.kind == chast::DisplayRecoveryCoordinatorActionKind::VerifySavedMode;
        }),
        "build a plan whose serialized DAG contains only explicit read-only checks");
    topology_reads = 0;
    std::vector<uint8_t> plan_bytes;
    require(chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
        "encode the exact read-only CCO1 plan before publication");
    Handle store;
    store.value = chast::create_display_recovery_coordinator_store(*reservation, plan_bytes, &error);
    require(store.value != INVALID_HANDLE_VALUE, "publish the read-only plan into isolated protected storage");
    if (store.value == INVALID_HANDLE_VALUE) return;
    chast::DisplayRecoveryCoordinatorReview review;
    chast::DisplayRecoveryCoordinatorApproval approval;
    require(chast::review_display_recovery_coordinator_plan(*reservation, store.value, review, &error) &&
        chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
            review.canonical_plan_sha256_hex, approval, &error),
        "explicitly approve the exact canonical read-only plan before progress is allowed");

    require(chast::append_display_recovery_coordinator_store(*reservation, store.value,
            chast::DisplayRecoveryCoordinatorRecordKind::ActionIntent, 1, {0x01}, &error),
        "simulate a process interruption after the first read-only action intent was flushed");
    chast::DisplayRecoveryCoordinatorVerificationResult result;
    chast::DisplayRecoveryCoordinatorJournal journal;
    require(!chast::verify_display_recovery_coordinator_plan_readonly(*reservation, store.value,
            result, &error, backend, hooks) &&
        chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
        journal.records.size() == 8 &&
        journal.records.back().kind == chast::DisplayRecoveryCoordinatorRecordKind::ObservationReceipt,
        "retain the durable first-round receipt when an independent confirmation sample is interrupted");
    interrupt_after_receipt = false;
    require(chast::verify_display_recovery_coordinator_plan_readonly(*reservation, store.value,
            result, &error, backend, hooks) && result.complete &&
        result.verified_actions == result.total_actions && result.sources_remain_pending,
        "resume safely from the exact persisted receipt and independently verify every read-only action");
    require(chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
        journal.records.size() == plan.actions.size() * 3 &&
        journal.records.front().kind == chast::DisplayRecoveryCoordinatorRecordKind::ActionIntent &&
        journal.records.back().kind == chast::DisplayRecoveryCoordinatorRecordKind::EffectConfirmed &&
        backend_state->changes == 0,
        "persist ordered intent/receipt/confirmation evidence without invoking the mode writer");
    require(chast::verify_display_recovery_coordinator_plan_readonly(*reservation, store.value,
            result, &error, backend, hooks) && result.complete &&
        journal.records.size() == plan.actions.size() * 3,
        "reopening a fully verified journal is idempotent and does not repeat device work");

    CloseHandle(store.value); store.value = INVALID_HANDLE_VALUE;
    require(DeleteFileW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != FALSE &&
        DeleteFileW(chast::display_driver_recovery_coordinator_approval_path().c_str()) != FALSE,
        "remove only the completed isolated plan and approval before the write-action rejection case");

    auto changed = baseline;
    chast::DisplayUninstallTopology changed_topology;
    require(chast::decode_display_uninstall_topology(baseline, changed_topology, &error) &&
        !changed_topology.layout.paths.empty(), "prepare a distinct current-layout sample for a write plan");
    auto& path = changed_topology.layout.paths.back();
    require(path.sourceInfo.modeInfoIdx < changed_topology.layout.modes.size(),
        "write-plan fixture retains a source mode");
    changed_topology.layout.modes[path.sourceInfo.modeInfoIdx].sourceMode.position.x += 24;
    require(chast::encode_display_uninstall_topology(changed_topology, changed, &error),
        "encode the changed observed layout while preserving all exact output identities");
    hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) { bytes = changed; return true; };
    auto restore_request = planner_request(fixture.topology_reference.identity.transaction_id,
        fixture.mode_reference.identity.transaction_id, baseline,
        Disposition::RestoreToSelectedTarget, Disposition::RestoreToSelectedTarget,
        planner_mode_value(1920, 1080, 0), planner_mode_value(1600, 900, -1600));
    require(chast::build_display_recovery_coordinator_plan(*reservation, restore_request, plan,
            &error, backend, hooks) &&
        std::any_of(plan.actions.begin(), plan.actions.end(), [](const auto& action) {
            return action.kind == chast::DisplayRecoveryCoordinatorActionKind::RestoreLayout ||
                action.kind == chast::DisplayRecoveryCoordinatorActionKind::RestoreRuntimeMode ||
                action.kind == chast::DisplayRecoveryCoordinatorActionKind::RestoreSavedMode;
        }), "prepare a valid approved plan that contains actual device-write actions");
    require(chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
        "encode the valid write plan solely for the verifier refusal case");
    store.value = chast::create_display_recovery_coordinator_store(*reservation, plan_bytes, &error);
    require(store.value != INVALID_HANDLE_VALUE, "publish the isolated write plan for fail-closed dispatch validation");
    if (store.value != INVALID_HANDLE_VALUE) {
        require(chast::review_display_recovery_coordinator_plan(*reservation, store.value, review, &error) &&
            chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
                review.canonical_plan_sha256_hex, approval, &error),
            "approve only the exact plan used to verify the read-only executor's action gate");
        require(!chast::verify_display_recovery_coordinator_plan_readonly(*reservation, store.value,
                result, &error, backend, hooks) &&
            result.verified_actions == 0 && backend_state->changes == 0 &&
            chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
            journal.records.empty(),
            "refuse every plan with a write action before appending progress or touching a device");
        CloseHandle(store.value); store.value = INVALID_HANDLE_VALUE;
        require(DeleteFileW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != FALSE &&
            DeleteFileW(chast::display_driver_recovery_coordinator_approval_path().c_str()) != FALSE,
            "clean up only the isolated write-plan test records");
    }
    std::printf("approved read-only recovery coordinator verification scenarios passed\n");
}
