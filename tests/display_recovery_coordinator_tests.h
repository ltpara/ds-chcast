// CCO1 is deliberately tested as an unapproved codec. Passing these tests
// proves canonical structure and integrity checks only; the codec does not
// authenticate its SID/time claims or authorize any device action.
#include "win/display_recovery_coordinator.h"
#include "win/display_recovery_coordinator_journal.h"
#include "win/display_recovery_coordinator_store.h"
namespace {
chast::PersistentModeSemanticValue coordinator_mode_value(DWORD width, DWORD height) {
    chast::PersistentModeSemanticValue value;
    value.fields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL |
        DM_POSITION | DM_DISPLAYORIENTATION | DM_DISPLAYFLAGS | DM_DISPLAYFIXEDOUTPUT;
    value.width = width; value.height = height; value.refresh_hz = 60; value.bits_per_pixel = 32;
    value.position_x = 1920; value.position_y = 0; value.orientation = DMDO_DEFAULT;
    value.display_flags = 0; value.fixed_output = DMDFO_DEFAULT;
    return value;
}

chast::DisplayRecoveryCoordinatorPlan coordinator_fixture_plan(CompensationBindingFixture& fixture) {
    auto& source = fixture.prepared.source;
    const auto decision = fixture.decision();
    chast::DisplayDriverRecoveryBinding topology_binding, mode_binding;
    require(chast::bind_display_driver_recovery_reference(source.lifecycle.value, source.compensation.value,
        fixture.topology.value, chast::DisplayRecoveryKind::Topology, source.operation, decision,
        topology_binding, &source.error) &&
        chast::bind_display_driver_recovery_reference(source.lifecycle.value, source.compensation.value,
            fixture.persistent_mode.value, chast::DisplayRecoveryKind::PersistentMode,
            source.operation, decision, mode_binding, &source.error),
        "bind both isolated CCO1 source journals to the original compensation decision");

    chast::DisplayRecoveryCoordinatorPlan plan;
    plan.operation_id = source.operation;
    plan.source_decision_id = decision;
    plan.decision_id = chast::new_display_driver_lifecycle_id(&source.error);
    plan.claimed_administrator_sid = "S-1-5-18";
    plan.claimed_approved_at_utc = "2026-12-02T00:00:00Z";
    plan.target_layout = source.baseline.topology;

    chast::DisplayRecoveryCoordinatorSource topology;
    topology.binding = std::move(topology_binding);
    topology.disposition = chast::DisplayRecoveryCoordinatorDisposition::PreserveObservedValue;
    plan.sources.push_back(std::move(topology));

    chast::DisplayRecoveryCoordinatorSource mode;
    mode.binding = std::move(mode_binding);
    mode.disposition = chast::DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget;
    mode.output_index = 1;
    mode.monitor_interface = L"\\\\?\\display#virtual";
    mode.monitor_instance = L"monitor\\old";
    mode.target_adapter = {10, 0};
    mode.target_id = 11;
    plan.sources.push_back(std::move(mode));

    for (uint32_t plane = 0; plane != 2; ++plane) {
        chast::DisplayRecoveryCoordinatorModeTarget target;
        target.output_index = 1;
        target.plane = plane;
        target.monitor_interface = L"\\\\?\\display#virtual";
        target.monitor_instance = L"monitor\\old";
        target.target_adapter = {10, 0};
        target.target_id = 11;
        target.value = coordinator_mode_value(plane ? 1600 : 1920, plane ? 900 : 1080);
        plan.mode_targets.push_back(std::move(target));
    }

    using Action = chast::DisplayRecoveryCoordinatorAction;
    using Kind = chast::DisplayRecoveryCoordinatorActionKind;
    Action saved_restore; saved_restore.id = 1; saved_restore.kind = Kind::RestoreSavedMode;
    saved_restore.source_index = 1; saved_restore.mode_target_index = 1;
    plan.actions.push_back(saved_restore);
    Action saved_verify; saved_verify.id = 2; saved_verify.kind = Kind::VerifySavedMode;
    saved_verify.source_index = 1; saved_verify.mode_target_index = 1; saved_verify.predecessors = {1};
    plan.actions.push_back(saved_verify);
    Action runtime_restore; runtime_restore.id = 3; runtime_restore.kind = Kind::RestoreRuntimeMode;
    runtime_restore.source_index = 1; runtime_restore.mode_target_index = 0; runtime_restore.predecessors = {2};
    plan.actions.push_back(runtime_restore);
    Action runtime_verify; runtime_verify.id = 4; runtime_verify.kind = Kind::VerifyRuntimeMode;
    runtime_verify.source_index = 1; runtime_verify.mode_target_index = 0; runtime_verify.predecessors = {3};
    plan.actions.push_back(runtime_verify);
    Action preserved_topology; preserved_topology.id = 5; preserved_topology.kind = Kind::VerifyLayout;
    preserved_topology.source_index = 0; preserved_topology.predecessors = {2, 4};
    plan.actions.push_back(preserved_topology);
    Action final_layout; final_layout.id = 6; final_layout.kind = Kind::VerifyLayout;
    final_layout.predecessors = {4, 5};
    plan.actions.push_back(final_layout);
    return plan;
}

void display_recovery_coordinator_plan_tests() {
    CompensationBindingFixture fixture(4390);
    auto plan = coordinator_fixture_plan(fixture);
    std::string error;
    std::vector<uint8_t> bytes;
    const bool sealed = chast::seal_display_recovery_coordinator_plan(plan, &error);
    const bool valid = sealed && chast::validate_display_recovery_coordinator_plan(plan, &error);
    const bool encoded = valid && chast::encode_display_recovery_coordinator_plan(plan, bytes, &error);
    if (!sealed || !valid || !encoded) std::printf("CCO1 plan build failed: %s\n", error.c_str());
    require(sealed && valid && encoded,
        "seal only the target hash and encode a complete explicit layout/runtime/saved plan");

    chast::DisplayRecoveryCoordinatorPlan decoded;
    require(chast::decode_display_recovery_coordinator_plan(bytes, decoded, &error) &&
        decoded.operation_id == plan.operation_id && decoded.decision_id == plan.decision_id &&
        decoded.claimed_administrator_sid == plan.claimed_administrator_sid &&
        decoded.mode_targets.size() == 2 && decoded.mode_targets[0].plane == 0 &&
        decoded.mode_targets[1].plane == 1 && decoded.mode_targets[1].value.width == 1600 &&
        decoded.sources.size() == 2 &&
        decoded.sources[0].disposition == chast::DisplayRecoveryCoordinatorDisposition::PreserveObservedValue &&
        decoded.actions.size() == plan.actions.size(),
        "canonical roundtrip preserves both explicitly selected mode planes and each source disposition");

    auto missing_saved_plane = plan;
    missing_saved_plane.mode_targets.pop_back();
    require(!chast::seal_display_recovery_coordinator_plan(missing_saved_plane, &error),
        "a CPM1 source cannot omit its separate saved-registry target");

    auto disposition_mismatch = plan;
    disposition_mismatch.sources[0].disposition =
        chast::DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget;
    require(!chast::validate_display_recovery_coordinator_plan(disposition_mismatch, &error),
        "a preserved topology source cannot be silently changed to a restore disposition");

    auto missing_dag_edge = plan;
    missing_dag_edge.actions[1].predecessors.clear();
    require(!chast::validate_display_recovery_coordinator_plan(missing_dag_edge, &error),
        "mode verification must depend on completion of its mode restore action");

    auto changed_target = plan;
    changed_target.mode_targets[1].value.width = 1680;
    require(!chast::validate_display_recovery_coordinator_plan(changed_target, &error),
        "changing a selected saved-plane target invalidates the sealed target hash");

    auto forged_claims = plan;
    forged_claims.claimed_administrator_sid = "S-1-5-21-999-888-777-1001";
    forged_claims.claimed_approved_at_utc = "2000-01-01T00:00:00Z";
    std::vector<uint8_t> claimed_bytes;
    require(chast::seal_display_recovery_coordinator_plan(forged_claims, &error) &&
        chast::encode_display_recovery_coordinator_plan(forged_claims, claimed_bytes, &error),
        "the codec treats SID and time as syntactic claims and exposes no approval result");

    auto damaged = bytes;
    damaged[12] ^= 0x40;
    require(!chast::decode_display_recovery_coordinator_plan(damaged, decoded, &error) && decoded.operation_id.empty(),
        "a changed encoded plan with a stale checksum is rejected without partial publication");
    auto truncated = bytes;
    truncated.pop_back();
    require(!chast::decode_display_recovery_coordinator_plan(truncated, decoded, &error) && decoded.operation_id.empty(),
        "truncated CCO1 bytes are rejected without partial publication");

    std::printf("unapproved recovery coordinator codec scenarios: 9/9 PASS\n");
}

void display_recovery_coordinator_journal_tests() {
    CompensationBindingFixture fixture(4391);
    auto plan = coordinator_fixture_plan(fixture);
    std::string error;
    std::vector<uint8_t> plan_bytes;
    require(chast::seal_display_recovery_coordinator_plan(plan, &error) &&
        chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
        "prepare a valid unapproved plan for coordinator-journal codec tests");

    chast::DisplayRecoveryCoordinatorJournal journal;
    require(chast::create_display_recovery_coordinator_journal(plan_bytes, journal, &error) &&
        chast::validate_display_recovery_coordinator_journal(journal, &error),
        "bind an empty append-only journal to the exact canonical CCO1 bytes");
    require(!chast::append_display_recovery_coordinator_record(journal,
        chast::DisplayRecoveryCoordinatorRecordKind::WorkerReceipt, 1, {1}, &error),
        "reject a worker receipt before its durable action intent");
    require(!chast::append_display_recovery_coordinator_record(journal,
        chast::DisplayRecoveryCoordinatorRecordKind::ActionIntent, 2, {1}, &error),
        "reject skipping the first serialized DAG action");

    using Record = chast::DisplayRecoveryCoordinatorRecordKind;
    for (uint32_t action = 1; action <= plan.actions.size(); ++action) {
        const auto kind = plan.actions[action - 1].kind;
        const auto receipt = kind == chast::DisplayRecoveryCoordinatorActionKind::VerifyLayout ||
                kind == chast::DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode ||
                kind == chast::DisplayRecoveryCoordinatorActionKind::VerifySavedMode
            ? Record::ObservationReceipt : Record::WorkerReceipt;
        require(chast::append_display_recovery_coordinator_record(journal, Record::ActionIntent, action, {0x11}, &error),
            "append the next exact-plan action intent");
        require(!chast::append_display_recovery_coordinator_record(journal, Record::EffectConfirmed, action, {0x33}, &error),
            "reject effect confirmation before the action-specific receipt");
        require(chast::append_display_recovery_coordinator_record(journal, receipt, action, {0x22}, &error),
            "append the receipt kind required for the action after intent");
        require(chast::append_display_recovery_coordinator_record(journal, Record::EffectConfirmed, action, {0x33}, &error),
            "append independent-effect confirmation after the receipt");
    }
    require(chast::validate_display_recovery_coordinator_journal(journal, &error),
        "validate the complete serialized action record chain");
    std::vector<uint8_t> bytes;
    require(chast::encode_display_recovery_coordinator_journal(journal, bytes, &error),
        "encode the complete plan-bound journal");
    chast::DisplayRecoveryCoordinatorJournal decoded;
    require(chast::decode_display_recovery_coordinator_journal(bytes, decoded, &error) &&
        decoded.canonical_plan_bytes == plan_bytes && decoded.records.size() == plan.actions.size() * 3,
        "roundtrip preserves exact plan bytes and the complete action state chain");

    chast::DisplayRecoveryCoordinatorJournal prefix_journal;
    std::vector<uint8_t> prefix_bytes, extended_bytes;
    require(chast::create_display_recovery_coordinator_journal(plan_bytes, prefix_journal, &error) &&
        chast::encode_display_recovery_coordinator_journal(prefix_journal, prefix_bytes, &error) &&
        chast::append_display_recovery_coordinator_record(prefix_journal, Record::ActionIntent, 1, {0x11}, &error) &&
        chast::encode_display_recovery_coordinator_journal(prefix_journal, extended_bytes, &error) &&
        extended_bytes.size() > prefix_bytes.size() &&
        std::equal(prefix_bytes.begin(), prefix_bytes.end(), extended_bytes.begin()),
        "each state update extends the exact prior byte stream by one self-contained frame");

    auto wrong_transition = journal;
    wrong_transition.records[1].kind = Record::EffectConfirmed;
    require(!chast::validate_display_recovery_coordinator_journal(wrong_transition, &error),
        "reject a journal whose in-memory record skips the supervised receipt state");
    auto wrong_binding = journal;
    wrong_binding.records[0].action_target_sha256[0] ^= 1;
    require(!chast::validate_display_recovery_coordinator_journal(wrong_binding, &error),
        "reject an intent bound to a different action target");
    auto changed_plan = journal;
    changed_plan.canonical_plan_bytes[12] ^= 1;
    require(!chast::validate_display_recovery_coordinator_journal(changed_plan, &error),
        "reject changed plan bytes even when the caller retains the old exact-byte digest");
    auto truncated = bytes;
    truncated.pop_back();
    require(!chast::decode_display_recovery_coordinator_journal(truncated, decoded, &error) &&
        decoded.records.empty(), "reject a truncated journal without publishing partial records");
    auto damaged = bytes;
    damaged[damaged.size() - 33] ^= 0x80;
    require(!chast::decode_display_recovery_coordinator_journal(damaged, decoded, &error) &&
        decoded.records.empty(), "reject a damaged record chain with a stale whole-file checksum");

    // An interrupted intent or receipt remains an explicit incomplete tail;
    // later actions cannot begin, but the same action may structurally advance.
    chast::DisplayRecoveryCoordinatorJournal interrupted;
    require(chast::create_display_recovery_coordinator_journal(plan_bytes, interrupted, &error) &&
        chast::append_display_recovery_coordinator_record(interrupted, Record::ActionIntent, 1, {0x11}, &error) &&
        !chast::append_display_recovery_coordinator_record(interrupted, Record::ActionIntent, 2, {0x11}, &error) &&
        chast::append_display_recovery_coordinator_record(interrupted, Record::WorkerReceipt, 1, {0x22}, &error) &&
        !chast::append_display_recovery_coordinator_record(interrupted, Record::ActionIntent, 2, {0x11}, &error),
        "preserve incomplete action state and prevent later actions from bypassing it");
    chast::DisplayRecoveryCoordinatorJournal adopted;
    require(chast::create_display_recovery_coordinator_journal(plan_bytes, adopted, &error) &&
        chast::append_display_recovery_coordinator_record(adopted, Record::ActionIntent, 1, {0x11}, &error) &&
        chast::append_display_recovery_coordinator_record(adopted, Record::RecoveryReceipt, 1, {0x44}, &error) &&
        chast::append_display_recovery_coordinator_record(adopted, Record::EffectConfirmed, 1, {0x55}, &error) &&
        chast::validate_display_recovery_coordinator_journal(adopted, &error),
        "accept an observation-based adoption receipt as a separate write-action transition");
    std::printf("unapproved recovery coordinator journal scenarios passed\n");
}

void display_recovery_coordinator_store_tests() {
    CompensationBindingFixture fixture(4392);
    auto& source = fixture.prepared.source;
    auto plan = coordinator_fixture_plan(fixture);
    std::string error;
    std::vector<uint8_t> plan_bytes;
    require(chast::seal_display_recovery_coordinator_plan(plan, &error) &&
        chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
        "prepare exact dependency-bound plan bytes for isolated protected-store tests");
    const auto operation = source.operation;
    chast::DisplayDriverRecoverySelection selection{
        fixture.topology_reference.identity.transaction_id,
        fixture.mode_reference.identity.transaction_id};
    release_binding_fixture_handles(fixture);
    auto reservation = chast::DisplayDriverRecoveryReservation::prepare(operation, selection, &error);
    require(reservation && reservation->active() && reservation->dependencies().size() == 2,
        "acquire exact lifecycle, dependency and topology lease capabilities before coordinator storage");
    if (!reservation) {
        std::printf("CCOJ1 reservation failed: %s\n", error.c_str());
        return;
    }
    Handle store;
    store.value = chast::create_display_recovery_coordinator_store(*reservation, plan_bytes, &error);
    require(store.value != INVALID_HANDLE_VALUE,
        "atomically publish an ACL-checked CCOJ1 first frame under the active joint reservation");
    if (store.value == INVALID_HANDLE_VALUE) {
        std::printf("CCOJ1 store create failed: %s\n", error.c_str());
        return;
    }
    require(GetFileAttributesW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != INVALID_FILE_ATTRIBUTES,
        "the coordinator decision occupies its fixed per-machine pending path");
    require(!chast::display_driver_finalization_disk_idle(&error) &&
        chast::display_driver_command_disk_idle(),
        "ordinary compensation/finalization admission is blocked while the coordinator marker remains pending");
    chast::DisplayDriverRecoveryBinding ordinary_binding;
    require(!chast::validate_display_driver_recovery_binding(INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE,
            INVALID_HANDLE_VALUE, chast::DisplayRecoveryKind::Topology, operation, plan.source_decision_id,
            fixture.topology_reference.identity.transaction_id, true, ordinary_binding, &error) &&
        ordinary_binding.operation_id.empty() && error.find("multi-transaction display recovery is pending") != std::string::npos,
        "ordinary CDB1 validation cannot use the coordinator reservation's pending-marker exception");

    chast::DisplayRecoveryCoordinatorReview review;
    require(chast::review_display_recovery_coordinator_plan(*reservation, store.value, review, &error) &&
        review.plan.operation_id == operation && review.plan.decision_id == plan.decision_id &&
        review.canonical_plan_sha256_hex.size() == 64,
        "read-only review returns the exact persisted plan and its full canonical-byte SHA-256");
    chast::DisplayRecoveryCoordinatorApproval approval;
    require(!chast::append_display_recovery_coordinator_store(*reservation, store.value,
            chast::DisplayRecoveryCoordinatorRecordKind::ActionIntent, 1, {0x11}, &error),
        "action progress is blocked until an authenticated exact-plan approval exists");
    auto wrong_confirmation = review.canonical_plan_sha256_hex;
    wrong_confirmation[0] = wrong_confirmation[0] == '0' ? '1' : '0';
    require(!chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
            wrong_confirmation, approval, &error) && approval.operation_id.empty() &&
        GetFileAttributesW(chast::display_driver_recovery_coordinator_approval_path().c_str()) == INVALID_FILE_ATTRIBUTES,
        "a confirmation for different bytes cannot publish CCOA1 approval evidence");
    require(chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
            review.canonical_plan_sha256_hex, approval, &error) &&
        approval.canonical_plan_sha256 == review.canonical_plan_sha256 &&
        approval.administrator_sid == review.plan.sources[0].binding.recovery.identity.context.owner_sid &&
        chast::validate_display_recovery_coordinator_approval(*reservation, store.value, approval, &error),
        "CCOA1 records the actual elevated SID and exact source login context for the full reviewed plan bytes");
    require(!chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
            review.canonical_plan_sha256_hex, approval, &error),
        "a published administrator approval is immutable and cannot be overwritten");

    Handle competitor;
    competitor.value = chast::open_display_recovery_coordinator_store(*reservation, &error);
    require(competitor.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION,
        "an active coordinator writer excludes a competing process/handle");
    chast::DisplayRecoveryCoordinatorJournal loaded;
    require(chast::append_display_recovery_coordinator_store(*reservation, store.value,
            chast::DisplayRecoveryCoordinatorRecordKind::ActionIntent, 1, {0x11}, &error) &&
        chast::load_display_recovery_coordinator_store(*reservation, store.value, loaded, &error) &&
        loaded.records.size() == 1 && loaded.records[0].kind == chast::DisplayRecoveryCoordinatorRecordKind::ActionIntent,
        "after approval, append and flush a single intent, then validate it from the protected disk handle");

    CloseHandle(store.value); store.value = INVALID_HANDLE_VALUE;
    reservation.reset();
    reservation = chast::DisplayDriverRecoveryReservation::prepare(operation, selection, &error);
    if (!reservation) std::printf("CCOJ1 reservation resume failed: %s\n", error.c_str());
    require(reservation && reservation->active(),
        "a fresh exact coordinator reservation can be reacquired while its own durable marker is pending");
    if (!reservation) return;
    store.value = chast::open_display_recovery_coordinator_store(*reservation, &error);
    require(store.value != INVALID_HANDLE_VALUE &&
        chast::load_display_recovery_coordinator_store(*reservation, store.value, loaded, &error) &&
        loaded.records.size() == 1 && loaded.canonical_plan_bytes == plan_bytes,
        "reopen under the same reservation and recover the exact plan plus durable prefix");
    if (store.value == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER initial_size{};
    require(GetFileSizeEx(store.value, &initial_size), "read the exact coordinator file size before crash injection");
    short_store_write = true;
    const bool receipt_written = chast::append_display_recovery_coordinator_store(*reservation, store.value,
        chast::DisplayRecoveryCoordinatorRecordKind::WorkerReceipt, 1, {0x22}, &error);
    short_store_write = false;
    require(!receipt_written && !chast::load_display_recovery_coordinator_store(*reservation, store.value, loaded, &error) &&
        loaded.records.empty(),
        "a simulated crash-truncated append is rejected and never decoded as a complete receipt");
    LARGE_INTEGER damaged_size{};
    require(GetFileSizeEx(store.value, &damaged_size) && damaged_size.QuadPart > initial_size.QuadPart,
        "the interrupted tail remains present for diagnosis rather than being truncated or repaired");
    const auto damaged_length = damaged_size.QuadPart;
    require(!chast::append_display_recovery_coordinator_store(*reservation, store.value,
            chast::DisplayRecoveryCoordinatorRecordKind::WorkerReceipt, 1, {0x22}, &error) &&
        GetFileSizeEx(store.value, &damaged_size) && damaged_size.QuadPart == damaged_length,
        "a damaged pending tail blocks every later append and remains byte-length stable");
    CloseHandle(store.value); store.value = INVALID_HANDLE_VALUE;
    require(chast::open_display_recovery_coordinator_store(*reservation, &error) == INVALID_HANDLE_VALUE,
        "reopen refuses the damaged fixed pending journal without deleting or truncating it");
    require(GetFileAttributesW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != INVALID_FILE_ATTRIBUTES,
        "damaged coordinator evidence continues to occupy the machine recovery gate");
    const auto coordinator_path = chast::display_driver_recovery_coordinator_pending_path();
    const auto approval_path = chast::display_driver_recovery_coordinator_approval_path();
    const auto displaced_path = coordinator_path + L".orphan-test";
    require(MoveFileExW(coordinator_path.c_str(), displaced_path.c_str(), MOVEFILE_WRITE_THROUGH) &&
        !chast::display_driver_recovery_coordinator_disk_idle(&error) &&
        MoveFileExW(displaced_path.c_str(), coordinator_path.c_str(), MOVEFILE_WRITE_THROUGH) &&
        GetFileAttributesW(approval_path.c_str()) != INVALID_FILE_ATTRIBUTES,
        "an orphaned immutable approval remains a machine recovery blocker if its coordinator file is missing");
    std::printf("protected recovery coordinator store scenarios passed\n");
}

void display_recovery_coordinator_approval_tests() {
    CompensationBindingFixture fixture(4393);
    auto& source = fixture.prepared.source;
    auto plan = coordinator_fixture_plan(fixture);
    std::string error;
    std::vector<uint8_t> plan_bytes;
    require(chast::seal_display_recovery_coordinator_plan(plan, &error) &&
        chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
        "prepare a canonical plan for approval damage and context checks");
    const auto operation = source.operation;
    const chast::DisplayDriverRecoverySelection selection{
        fixture.topology_reference.identity.transaction_id,
        fixture.mode_reference.identity.transaction_id};
    release_binding_fixture_handles(fixture);
    auto reservation = chast::DisplayDriverRecoveryReservation::prepare(operation, selection, &error);
    require(reservation && reservation->active(), "hold the exact source reservation during approval tests");
    if (!reservation) return;
    Handle store;
    store.value = chast::create_display_recovery_coordinator_store(*reservation, plan_bytes, &error);
    require(store.value != INVALID_HANDLE_VALUE, "publish the exact plan before approval review");
    if (store.value == INVALID_HANDLE_VALUE) return;

    chast::DisplayRecoveryCoordinatorReview review;
    chast::DisplayRecoveryCoordinatorApproval approval;
    require(chast::review_display_recovery_coordinator_plan(*reservation, store.value, review, &error),
        "prepare review data without writing approval state");
    require(!chast::validate_display_recovery_coordinator_approval(*reservation, store.value, approval, &error) &&
        approval.operation_id.empty(),
        "missing approval is not synthesized from the plan's claimed administrator SID or timestamp");
    require(chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
            review.canonical_plan_sha256_hex, approval, &error) &&
        chast::validate_display_recovery_coordinator_approval(*reservation, store.value, approval, &error),
        "publish and independently reopen one protected CCOA1 approval");

    const auto path = chast::display_driver_recovery_coordinator_approval_path();
    Handle damaged;
    damaged.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    require(damaged.value != INVALID_HANDLE_VALUE, "open only the isolated approval fixture for checksum injection");
    if (damaged.value != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER last{}; last.QuadPart = -1;
        BYTE tail = 0;
        DWORD count = 0;
        require(SetFilePointerEx(damaged.value, last, nullptr, FILE_END) &&
            ReadFile(damaged.value, &tail, 1, &count, nullptr) && count == 1,
            "read the last byte of the isolated CCOA1 fixture");
        tail ^= 0x80;
        require(SetFilePointerEx(damaged.value, last, nullptr, FILE_END) &&
            WriteFile(damaged.value, &tail, 1, &count, nullptr) && count == 1 && FlushFileBuffers(damaged.value),
            "damage only the isolated CCOA1 checksum byte");
        CloseHandle(damaged.value); damaged.value = INVALID_HANDLE_VALUE;
    }
    require(!chast::validate_display_recovery_coordinator_approval(*reservation, store.value, approval, &error) &&
        approval.operation_id.empty(),
        "a damaged CCOA1 approval is rejected without publishing partial decision data");
    require(!chast::append_display_recovery_coordinator_store(*reservation, store.value,
            chast::DisplayRecoveryCoordinatorRecordKind::ActionIntent, 1, {0x11}, &error) &&
        GetFileAttributesW(chast::display_driver_recovery_coordinator_approval_path().c_str()) != INVALID_FILE_ATTRIBUTES,
        "a damaged approval preserves its pending blocker and cannot authorize progress");
    CloseHandle(store.value); store.value = INVALID_HANDLE_VALUE;
    reservation.reset();
    chast::DisplayRecoveryCoordinatorReview operator_review;
    require(chast::review_pending_display_recovery_coordinator_plan(operator_review, &error) &&
        operator_review.canonical_plan_sha256_hex == review.canonical_plan_sha256_hex &&
        operator_review.plan.sources.size() == 2 && operator_review.plan.mode_targets.size() == 2,
        "operator review bootstraps dependency IDs, reacquires their exact reservation and revalidates the same full plan");
    std::printf("protected coordinator approval scenarios passed\n");
}
} // namespace
