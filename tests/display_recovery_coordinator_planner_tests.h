#include "win/display_recovery_coordinator_planner.h"

namespace {
chast::PersistentModeSemanticValue planner_mode_value(DWORD width, DWORD height, LONG x) {
    chast::PersistentModeSemanticValue value;
    value.fields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL |
        DM_POSITION | DM_DISPLAYORIENTATION | DM_DISPLAYFLAGS | DM_DISPLAYFIXEDOUTPUT;
    value.width = width;
    value.height = height;
    value.refresh_hz = 60;
    value.bits_per_pixel = 32;
    value.position_x = x;
    value.position_y = 0;
    value.orientation = DMDO_DEFAULT;
    value.display_flags = 0;
    value.fixed_output = DMDFO_DEFAULT;
    return value;
}

chast::DisplayRecoveryCoordinatorPlanRequest planner_request(
    const std::string& topology_id, const std::string& mode_id,
    const std::vector<uint8_t>& layout,
    chast::DisplayRecoveryCoordinatorDisposition topology_disposition,
    chast::DisplayRecoveryCoordinatorDisposition mode_disposition,
    const chast::PersistentModeSemanticValue& runtime,
    const chast::PersistentModeSemanticValue& saved) {
    chast::DisplayRecoveryCoordinatorPlanRequest request;
    request.target_layout = layout;
    request.sources.push_back({chast::DisplayRecoveryKind::Topology, topology_id, topology_disposition});
    request.sources.push_back({chast::DisplayRecoveryKind::PersistentMode, mode_id, mode_disposition});
    request.mode_targets.push_back({mode_id, 0, runtime});
    request.mode_targets.push_back({mode_id, 1, saved});
    return request;
}

void display_recovery_coordinator_planner_tests() {
    using Disposition = chast::DisplayRecoveryCoordinatorDisposition;
    CompensationBindingFixture fixture(4395);
    bind_both_recovery_dependencies(fixture);
    auto& source = fixture.prepared.source;
    const auto baseline_bytes = source.baseline.topology;
    release_binding_fixture_handles(fixture);
    chast::DisplayDriverRecoverySelection selection{
        fixture.topology_reference.identity.transaction_id,
        fixture.mode_reference.identity.transaction_id};
    auto reservation = chast::DisplayDriverRecoveryReservation::prepare(source.operation, selection, &source.error);
    require(reservation != nullptr, "reserve exact CCO1 planner source journals");

    std::vector<uint8_t> observed_layout = baseline_bytes;
    chast::DisplayDriverRecoveryObservationHooks hooks;
    hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) {
        bytes = observed_layout;
        return true;
    };
    hooks.desktop_ready = [](const chast::DisplayUninstallDesktopContext&, std::string*) { return true; };
    auto backend_state = std::make_shared<ReservationModeBackendState>();
    backend_state->runtime = reservation_mode_fixture_mode(1920, 1080, 0);
    auto backend = std::make_shared<ReservationModeBackend>(backend_state);

    const auto runtime_current = planner_mode_value(1920, 1080, 0);
    const auto saved_current = planner_mode_value(1600, 900, -1600);
    const auto runtime_original = planner_mode_value(1920, 1080, 0);
    const auto saved_original = planner_mode_value(1600, 900, -1600);
    auto request = planner_request(fixture.topology_reference.identity.transaction_id,
        fixture.mode_reference.identity.transaction_id, baseline_bytes,
        Disposition::PreserveObservedValue, Disposition::PreserveObservedValue,
        runtime_current, saved_current);
    chast::DisplayRecoveryCoordinatorPlan plan;
    std::string error;
    require(chast::build_display_recovery_coordinator_plan(*reservation, request, plan,
            &error, backend, hooks) &&
        chast::validate_display_recovery_coordinator_plan(plan, &error) &&
        plan.sources.size() == 2 && plan.mode_targets.size() == 2 &&
        plan.mode_targets[0].plane == 0 && plan.mode_targets[0].value == runtime_current &&
        plan.mode_targets[1].plane == 1 && plan.mode_targets[1].value == saved_current &&
        plan.actions.back().kind == chast::DisplayRecoveryCoordinatorActionKind::VerifyLayout &&
        backend_state->changes == 0,
        "build a preserved CCO1 plan only from explicit double-sampled current values without device writes");

    auto missing_disposition = request;
    missing_disposition.sources.pop_back();
    plan.operation_id = "stale";
    require(!chast::build_display_recovery_coordinator_plan(*reservation, missing_disposition,
            plan, &error, backend, hooks) && plan.operation_id.empty(),
        "reject an omitted source disposition without publishing a partial plan");

    auto wrong_source = request;
    wrong_source.sources[0].transaction_id = std::string(32, 'f');
    require(!chast::build_display_recovery_coordinator_plan(*reservation, wrong_source,
            plan, &error, backend, hooks),
        "reject a disposition that does not name the exact reserved dependency");

    auto changed_preserved_mode = request;
    changed_preserved_mode.mode_targets[0].value = planner_mode_value(2560, 1440, 0);
    require(!chast::build_display_recovery_coordinator_plan(*reservation, changed_preserved_mode,
            plan, &error, backend, hooks),
        "preserve disposition must equal the exact double-sampled runtime value");

    auto missing_saved_plane = request;
    missing_saved_plane.mode_targets.pop_back();
    require(!chast::build_display_recovery_coordinator_plan(*reservation, missing_saved_plane,
            plan, &error, backend, hooks),
        "reject plans that omit a separate saved-registry mode target");

    auto wanted_as_implicit_target = request;
    wanted_as_implicit_target.sources[1].disposition = Disposition::RestoreToSelectedTarget;
    wanted_as_implicit_target.mode_targets[0].value = planner_mode_value(2560, 1440, 0);
    require(!chast::build_display_recovery_coordinator_plan(*reservation, wanted_as_implicit_target,
            plan, &error, backend, hooks),
        "reject CPM1 wanted values as implicit final targets without explicit original/current evidence");

    chast::DisplayUninstallTopology changed_current;
    require(chast::decode_display_uninstall_topology(baseline_bytes, changed_current, &error) &&
        !changed_current.layout.paths.empty(), "prepare an isolated changed current topology");
    auto& changed_path = changed_current.layout.paths.back();
    require(changed_path.sourceInfo.modeInfoIdx < changed_current.layout.modes.size(),
        "fixture path has a complete source mode");
    changed_current.layout.modes[changed_path.sourceInfo.modeInfoIdx].sourceMode.position.x += 32;
    require(chast::encode_display_uninstall_topology(changed_current, observed_layout, &error),
        "encode a stable current layout whose exact outputs remain present");
    auto restore_request = planner_request(fixture.topology_reference.identity.transaction_id,
        fixture.mode_reference.identity.transaction_id, baseline_bytes,
        Disposition::RestoreToSelectedTarget, Disposition::RestoreToSelectedTarget,
        runtime_original, saved_original);
    require(chast::build_display_recovery_coordinator_plan(*reservation, restore_request, plan,
            &error, backend, hooks) &&
        plan.actions.front().kind == chast::DisplayRecoveryCoordinatorActionKind::RestoreLayout &&
        plan.actions.back().kind == chast::DisplayRecoveryCoordinatorActionKind::VerifyLayout &&
        plan.actions.size() == 6 && backend_state->changes == 0,
        "derive a serial restore DAG only for the explicitly selected recorded baseline and original mode planes");

    auto cvd6_payload = reservation_topology_fixture_payload(
        baseline_bytes, ReservationTopologyFixtureKind::Cvd6);
    ReservationTopologyFixtureRecovery cvd6_record{};
    std::memcpy(&cvd6_record, cvd6_payload.data(), sizeof(cvd6_record));
    auto& cvd6_expected = cvd6_record.versions[0].expected;
    const auto& cvd6_path = cvd6_expected.path[cvd6_expected.paths - 1];
    cvd6_expected.mode[cvd6_path.sourceInfo.modeInfoIdx].sourceMode.position.x += 16;
    std::memcpy(cvd6_payload.data(), &cvd6_record, sizeof(cvd6_record));
    chast::DisplayPrivacyRecoverySemantics cvd6_semantics;
    require(chast::decode_display_privacy_recovery_semantics(cvd6_payload, cvd6_semantics, &error),
        "decode a complete CVD6 target with a deliberately selected full-layout change");
    const auto cvd6_mapping = chast::map_display_privacy_topology_to_uninstall(changed_current, cvd6_semantics);
    require(cvd6_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::Complete,
        "map every selected CVD6 snapshot to unique CUT identities before target selection");
    chast::DisplayUninstallTopology cvd6_target;
    cvd6_target.desktop = changed_current.desktop;
    cvd6_target.layout = cvd6_semantics.selected.expected.layout;
    cvd6_target.interfaces.resize(cvd6_target.layout.paths.size());
    cvd6_target.instances.resize(cvd6_target.layout.paths.size());
    for (const auto& binding : cvd6_mapping.expected) {
        cvd6_target.interfaces[binding.recovery_output_index] = binding.monitor_interface;
        cvd6_target.instances[binding.recovery_output_index] = binding.monitor_instance;
    }
    std::vector<uint8_t> cvd6_target_bytes;
    require(chast::encode_display_uninstall_topology(cvd6_target, cvd6_target_bytes, &error),
        "canonicalize the exact, explicitly selected CVD6 expected layout");
    auto cvd6_request = planner_request(fixture.topology_reference.identity.transaction_id,
        fixture.mode_reference.identity.transaction_id, cvd6_target_bytes,
        Disposition::RestoreToSelectedTarget, Disposition::RestoreToSelectedTarget,
        runtime_original, saved_original);
    const bool cvd6_built = chast::build_display_recovery_coordinator_plan(*reservation,
        cvd6_request, plan, &error, backend, hooks);
    if (!cvd6_built) std::printf("CVD6 plan rejected: %s\n", error.c_str());
    require(!cvd6_built && error.find("not an exact current, uninstall-baseline, or mapped CVD6 snapshot") != std::string::npos,
        "reject a structurally valid CVD6 target that is not present in the reserved source journal");

    auto unpublished = plan;
    auto invalid_publish_request = restore_request;
    invalid_publish_request.target_layout.clear();
    HANDLE publication = chast::publish_display_recovery_coordinator_plan(*reservation,
        invalid_publish_request, unpublished, &error, backend, hooks);
    require(publication == INVALID_HANDLE_VALUE && unpublished.operation_id.empty(),
        "a failed plan-generation path does not publish a coordinator store");

    reservation.reset();

    CompensationBindingFixture mode_only_fixture(4397);
    auto& mode_only_source = mode_only_fixture.prepared.source;
    chast::DisplayDriverRecoveryBinding mode_only_binding;
    require(chast::bind_display_driver_recovery_reference(mode_only_source.lifecycle.value,
            mode_only_source.compensation.value, mode_only_fixture.persistent_mode.value,
            chast::DisplayRecoveryKind::PersistentMode, mode_only_source.operation,
            mode_only_fixture.decision(), mode_only_binding,
            &mode_only_source.error),
        "bind only the CPM1 dependency for a mode-only generation case");
    CloseHandle(mode_only_fixture.topology.value);
    mode_only_fixture.topology.value = nullptr;
    require(DeleteFileW(chast::display_topology_store_path().c_str()),
        "remove the unselected topology log from the isolated mode-only fixture");
    release_binding_fixture_handles(mode_only_fixture);
    chast::DisplayDriverRecoverySelection mode_only_selection{
        {}, mode_only_fixture.mode_reference.identity.transaction_id};
    auto mode_only_reservation = chast::DisplayDriverRecoveryReservation::prepare(
        mode_only_source.operation, mode_only_selection, &mode_only_source.error);
    require(mode_only_reservation != nullptr, "reserve only the exact CPM1 source");
    chast::DisplayDriverRecoveryObservationHooks mode_only_hooks;
    mode_only_hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) {
        bytes = mode_only_source.baseline.topology;
        return true;
    };
    mode_only_hooks.desktop_ready = [](const chast::DisplayUninstallDesktopContext&, std::string*) { return true; };
    auto mode_only_backend_state = std::make_shared<ReservationModeBackendState>();
    mode_only_backend_state->runtime = reservation_mode_fixture_mode(1920, 1080, 0);
    auto mode_only_backend = std::make_shared<ReservationModeBackend>(mode_only_backend_state);
    chast::DisplayRecoveryCoordinatorPlanRequest mode_only_request;
    mode_only_request.target_layout = mode_only_source.baseline.topology;
    mode_only_request.sources.push_back({chast::DisplayRecoveryKind::PersistentMode,
        mode_only_fixture.mode_reference.identity.transaction_id, Disposition::PreserveObservedValue});
    mode_only_request.mode_targets.push_back({mode_only_fixture.mode_reference.identity.transaction_id,
        0, runtime_original});
    mode_only_request.mode_targets.push_back({mode_only_fixture.mode_reference.identity.transaction_id,
        1, saved_original});
    require(chast::build_display_recovery_coordinator_plan(*mode_only_reservation, mode_only_request,
            plan, &error, mode_only_backend, mode_only_hooks) && plan.sources.size() == 1 &&
        plan.actions.size() == 3 && backend_state->changes == 0,
        "build a mode-only plan against the double-sampled current layout without a topology source");
    mode_only_reservation.reset();

    CompensationBindingFixture cvd6_target_fixture(4398);
    auto& cvd6_source = cvd6_target_fixture.prepared.source;
    auto source_payload = reservation_topology_fixture_payload(
        cvd6_source.baseline.topology, ReservationTopologyFixtureKind::Cvd6);
    ReservationTopologyFixtureRecovery source_record{};
    std::memcpy(&source_record, source_payload.data(), sizeof(source_record));
    auto& source_expected = source_record.versions[0].expected;
    const auto& source_path = source_expected.path[source_expected.paths - 1];
    source_expected.mode[source_path.sourceInfo.modeInfoIdx].sourceMode.position.x += 16;
    std::memcpy(source_payload.data(), &source_record, sizeof(source_record));
    require(chast::append_display_topology_record(cvd6_target_fixture.topology.value,
            chast::DisplayTopologyRecordKind::Recovery, source_payload.data(), source_payload.size(),
            &cvd6_source.error) &&
        chast::capture_display_recovery_reference(cvd6_target_fixture.topology.value,
            chast::display_topology_store_path(), chast::DisplayRecoveryKind::Topology,
            cvd6_target_fixture.topology_reference, &cvd6_source.error),
        "bind a changed complete CVD6 expected layout into the isolated source journal");
    bind_both_recovery_dependencies(cvd6_target_fixture);
    const auto cvd6_baseline_bytes = cvd6_source.baseline.topology;
    release_binding_fixture_handles(cvd6_target_fixture);
    chast::DisplayDriverRecoverySelection cvd6_selection{
        cvd6_target_fixture.topology_reference.identity.transaction_id,
        cvd6_target_fixture.mode_reference.identity.transaction_id};
    auto cvd6_reservation = chast::DisplayDriverRecoveryReservation::prepare(
        cvd6_source.operation, cvd6_selection, &cvd6_source.error);
    require(cvd6_reservation != nullptr, "reserve the exact source containing the selected CVD6 target");
    chast::DisplayUninstallTopology cvd6_base;
    require(chast::decode_display_uninstall_topology(cvd6_baseline_bytes, cvd6_base, &error),
        "decode CUT baseline for the bound CVD6 target case");
    chast::DisplayPrivacyRecoverySemantics bound_semantics;
    require(chast::decode_display_privacy_recovery_semantics(source_payload, bound_semantics, &error),
        "decode the bound CVD6 target candidate");
    const auto bound_mapping = chast::map_display_privacy_topology_to_uninstall(cvd6_base, bound_semantics);
    require(bound_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::Complete,
        "map the bound CVD6 snapshots to the exact uninstall outputs");
    chast::DisplayUninstallTopology bound_target;
    bound_target.desktop = cvd6_base.desktop;
    bound_target.layout = bound_semantics.selected.expected.layout;
    bound_target.interfaces.resize(bound_target.layout.paths.size());
    bound_target.instances.resize(bound_target.layout.paths.size());
    for (const auto& binding : bound_mapping.expected) {
        bound_target.interfaces[binding.recovery_output_index] = binding.monitor_interface;
        bound_target.instances[binding.recovery_output_index] = binding.monitor_instance;
    }
    std::vector<uint8_t> bound_target_bytes;
    require(chast::encode_display_uninstall_topology(bound_target, bound_target_bytes, &error),
        "encode the exact target represented by the reserved CVD6 source");
    chast::DisplayDriverRecoveryObservationHooks bound_hooks;
    bound_hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) {
        bytes = cvd6_baseline_bytes;
        return true;
    };
    bound_hooks.desktop_ready = [](const chast::DisplayUninstallDesktopContext&, std::string*) { return true; };
    auto bound_mode_state = std::make_shared<ReservationModeBackendState>();
    bound_mode_state->runtime = reservation_mode_fixture_mode(1920, 1080, 0);
    auto bound_backend = std::make_shared<ReservationModeBackend>(bound_mode_state);
    auto bound_request = planner_request(cvd6_target_fixture.topology_reference.identity.transaction_id,
        cvd6_target_fixture.mode_reference.identity.transaction_id, bound_target_bytes,
        Disposition::RestoreToSelectedTarget, Disposition::RestoreToSelectedTarget,
        runtime_original, saved_original);
    require(chast::build_display_recovery_coordinator_plan(*cvd6_reservation, bound_request,
            plan, &error, bound_backend, bound_hooks) && plan.target_layout == bound_target_bytes,
        "accept a complete CVD6 target only when its exact evidence is inside the reserved source journal");
    cvd6_reservation.reset();

    CompensationBindingFixture missing_output_fixture(4396,
        ReservationTopologyFixtureKind::Cvd6NoModeOutput);
    bind_both_recovery_dependencies(missing_output_fixture);
    auto& missing_source = missing_output_fixture.prepared.source;
    const auto missing_baseline_bytes = missing_source.baseline.topology;
    release_binding_fixture_handles(missing_output_fixture);
    chast::DisplayDriverRecoverySelection missing_selection{
        missing_output_fixture.topology_reference.identity.transaction_id,
        missing_output_fixture.mode_reference.identity.transaction_id};
    auto missing_reservation = chast::DisplayDriverRecoveryReservation::prepare(
        missing_source.operation, missing_selection, &missing_source.error);
    require(missing_reservation != nullptr, "reserve CVD6 evidence with a deliberately absent target output");
    chast::DisplayUninstallTopology missing_baseline;
    require(chast::decode_display_uninstall_topology(missing_baseline_bytes, missing_baseline, &error),
        "decode the isolated baseline for missing-output case");
    const auto missing_payload = reservation_topology_fixture_payload(
        missing_baseline_bytes, ReservationTopologyFixtureKind::Cvd6NoModeOutput);
    chast::DisplayPrivacyRecoverySemantics missing_semantics;
    require(chast::decode_display_privacy_recovery_semantics(missing_payload, missing_semantics, &error),
        "decode the isolated one-output CVD6 candidate");
    auto missing_mapping = chast::map_display_privacy_topology_to_uninstall(missing_baseline, missing_semantics);
    require(missing_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::Complete,
        "the one-output candidate still has an exact CUT2 identity map");
    chast::DisplayUninstallTopology missing_target;
    missing_target.desktop = missing_baseline.desktop;
    missing_target.layout = missing_semantics.selected.expected.layout;
    missing_target.interfaces.resize(missing_target.layout.paths.size());
    missing_target.instances.resize(missing_target.layout.paths.size());
    for (const auto& binding : missing_mapping.expected) {
        missing_target.interfaces[binding.recovery_output_index] = binding.monitor_interface;
        missing_target.instances[binding.recovery_output_index] = binding.monitor_instance;
    }
    std::vector<uint8_t> missing_target_bytes;
    require(chast::encode_display_uninstall_topology(missing_target, missing_target_bytes, &error),
        "canonicalize the explicit CVD6 candidate that omits an active PnP output");
    chast::DisplayDriverRecoveryObservationHooks missing_hooks;
    missing_hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) {
        bytes = missing_baseline_bytes;
        return true;
    };
    missing_hooks.desktop_ready = [](const chast::DisplayUninstallDesktopContext&, std::string*) { return true; };
    auto missing_backend_state = std::make_shared<ReservationModeBackendState>();
    auto missing_backend = std::make_shared<ReservationModeBackend>(missing_backend_state);
    auto missing_request = planner_request(missing_output_fixture.topology_reference.identity.transaction_id,
        missing_output_fixture.mode_reference.identity.transaction_id, missing_target_bytes,
        Disposition::RestoreToSelectedTarget, Disposition::RestoreToSelectedTarget,
        runtime_original, saved_original);
    require(!chast::build_display_recovery_coordinator_plan(*missing_reservation, missing_request,
            plan, &error, missing_backend, missing_hooks),
        "refuse a target whose output set would require unsupported PnP recreation");
    missing_reservation.reset();
    std::printf("explicit recovery coordinator planner scenarios: 12/12 PASS\n");
}
} // namespace
