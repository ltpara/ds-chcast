#define NOMINMAX
#include "win/display_recovery_coordinator_planner.h"
#include "win/display_driver_lifecycle_store.h"
#include "win/display_recovery_semantics.h"
#include "win/display_uninstall_topology.h"
#include <algorithm>
#include <cwchar>

namespace chast {
namespace {
bool fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}

bool same_luid(LUID left, LUID right) {
    return left.LowPart == right.LowPart && left.HighPart == right.HighPart;
}

bool same_wide(const std::wstring& left, const std::wstring& right) {
    return !left.empty() && !right.empty() && _wcsicmp(left.c_str(), right.c_str()) == 0;
}

bool same_binding(const DisplayDriverRecoveryBinding& left,
    const DisplayDriverRecoveryBinding& right) {
    return left.operation_id == right.operation_id &&
        left.authorization.decision_id == right.authorization.decision_id &&
        left.authorization.actor_sid == right.authorization.actor_sid &&
        left.authorization.acknowledged_at == right.authorization.acknowledged_at &&
        left.compensation_sequence == right.compensation_sequence &&
        left.recovery == right.recovery;
}

bool read_current_layout(const DisplayUninstallTopology& baseline,
    const DisplayDriverRecoveryObservationHooks& hooks,
    std::vector<uint8_t>& bytes, std::string* error) {
    bytes.clear();
    const auto capture = hooks.current_topology ? hooks.current_topology :
        DisplayUninstallTopologyReader([](std::vector<uint8_t>& value, std::string* capture_error) {
            return capture_display_uninstall_topology(value, capture_error);
        });
    const auto ready = hooks.desktop_ready ? hooks.desktop_ready :
        std::function<bool(const DisplayUninstallDesktopContext&, std::string*)>(display_uninstall_desktop_ready);
    std::vector<uint8_t> first, second;
    for (auto* sample : {&first, &second}) {
        if (!capture(*sample, error)) return false;
        DisplayUninstallTopology current;
        if (!decode_display_uninstall_topology(*sample, current, error) || !current.desktop.has_boot_id ||
            current.desktop != baseline.desktop)
            return fail(error, "current topology is not bound to the uninstall login and boot context");
        if (!ready(current.desktop, error)) return false;
    }
    if (first != second)
        return fail(error, "current CCD topology changed during its reserved double-sample observation");
    bytes = std::move(second);
    return true;
}

bool append_snapshot_target(const DisplayPrivacyTopologySemantics& source,
    const std::vector<DisplayRecoveryTopologyOutputBinding>& bindings,
    const DisplayUninstallTopology& baseline, std::vector<std::vector<uint8_t>>& candidates,
    std::string* error) {
    if (bindings.size() != source.layout.paths.size())
        return fail(error, "CVD6 target does not have a complete output identity map");
    DisplayUninstallTopology target;
    target.desktop = baseline.desktop;
    target.layout = source.layout;
    target.interfaces.resize(source.layout.paths.size());
    target.instances.resize(source.layout.paths.size());
    std::vector<bool> mapped(source.layout.paths.size(), false);
    for (const auto& binding : bindings) {
        if (binding.recovery_output_index >= source.layout.paths.size() ||
            binding.uninstall_output_index >= baseline.instances.size() ||
            mapped[binding.recovery_output_index] ||
            !same_wide(source.monitor_interfaces[binding.recovery_output_index], binding.monitor_interface))
            return fail(error, "CVD6 target has an ambiguous or inconsistent CUT identity map");
        const auto index = binding.recovery_output_index;
        target.interfaces[index] = binding.monitor_interface;
        target.instances[index] = binding.monitor_instance;
        mapped[index] = true;
    }
    if (std::find(mapped.begin(), mapped.end(), false) != mapped.end())
        return fail(error, "CVD6 target omits a mapped output identity");
    std::vector<uint8_t> encoded;
    if (!encode_display_uninstall_topology(target, encoded, error))
        return fail(error, "cannot canonicalize the selected CVD6 layout as a boot-bound CUT target");
    candidates.push_back(std::move(encoded));
    return true;
}

bool same_output_identity(const DisplayUninstallTopology& left, size_t li,
    const DisplayUninstallTopology& right, size_t ri) {
    const auto& a = left.layout.paths[li];
    const auto& b = right.layout.paths[ri];
    return same_wide(left.interfaces[li], right.interfaces[ri]) &&
        same_wide(left.instances[li], right.instances[ri]) &&
        same_luid(a.targetInfo.adapterId, b.targetInfo.adapterId) &&
        a.targetInfo.id == b.targetInfo.id;
}

bool exact_current_output_set(const DisplayUninstallTopology& target,
    const DisplayUninstallTopology& current, std::string* error) {
    if (target.layout.paths.size() != current.layout.paths.size() ||
        target.interfaces.size() != target.layout.paths.size() ||
        target.instances.size() != target.layout.paths.size() ||
        current.interfaces.size() != current.layout.paths.size() ||
        current.instances.size() != current.layout.paths.size())
        return fail(error, "selected target changes the active output set; exact output recreation is unavailable");
    std::vector<bool> matched(current.layout.paths.size(), false);
    for (size_t i = 0; i < target.layout.paths.size(); ++i) {
        size_t found = current.layout.paths.size();
        for (size_t j = 0; j < current.layout.paths.size(); ++j) {
            if (!same_output_identity(target, i, current, j)) continue;
            if (found != current.layout.paths.size())
                return fail(error, "selected target output identity is ambiguous in the current CCD layout");
            found = j;
        }
        if (found == current.layout.paths.size() || matched[found])
            return fail(error, "selected target requires a missing or duplicate PnP output");
        matched[found] = true;
    }
    if (std::find(matched.begin(), matched.end(), false) != matched.end())
        return fail(error, "selected target would deactivate an output absent from its explicit target");
    return true;
}

bool find_target_output(const DisplayUninstallTopology& target,
    const DisplayRecoveryOutputMapping& mapping, const std::wstring& monitor_interface,
    uint32_t& index) {
    size_t found = target.layout.paths.size();
    for (size_t i = 0; i < target.layout.paths.size(); ++i) {
        if (!same_wide(target.interfaces[i], monitor_interface) ||
            !same_wide(target.instances[i], mapping.monitor_instance) ||
            !same_luid(target.layout.paths[i].targetInfo.adapterId, mapping.target_adapter) ||
            target.layout.paths[i].targetInfo.id != mapping.target_id) continue;
        if (found != target.layout.paths.size()) return false;
        found = i;
    }
    if (found == target.layout.paths.size() || found > UINT32_MAX) return false;
    index = static_cast<uint32_t>(found);
    return true;
}

bool claimed_metadata(DisplayRecoveryCoordinatorPlan& plan, std::string* error) {
    plan.decision_id = new_display_driver_lifecycle_id(error);
    if (plan.decision_id.empty()) return false;
    DisplayUninstallDesktopContext context;
    if (!read_display_uninstall_context(context, error))
        return fail(error, "cannot bind the generated plan's informational actor claim to the current Windows token");
    plan.claimed_administrator_sid = context.owner_sid;
    SYSTEMTIME now{};
    GetSystemTime(&now);
    char timestamp[21]{};
    if (sprintf_s(timestamp, "%04u-%02u-%02uT%02u:%02u:%02uZ",
            static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth),
            static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
            static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond)) != 20)
        return fail(error, "cannot format the generated plan's informational UTC timestamp");
    plan.claimed_approved_at_utc.assign(timestamp, timestamp + 20);
    return true;
}

void append_action(DisplayRecoveryCoordinatorPlan& plan,
    DisplayRecoveryCoordinatorActionKind kind, uint32_t source_index,
    uint32_t mode_target_index, uint32_t previous_id) {
    DisplayRecoveryCoordinatorAction action;
    action.id = static_cast<uint32_t>(plan.actions.size() + 1);
    action.kind = kind;
    action.source_index = source_index;
    action.mode_target_index = mode_target_index;
    if (previous_id) action.predecessors.push_back(previous_id);
    plan.actions.push_back(std::move(action));
}
} // namespace

bool build_display_recovery_coordinator_plan(
    DisplayDriverRecoveryReservation& reservation,
    const DisplayRecoveryCoordinatorPlanRequest& request,
    DisplayRecoveryCoordinatorPlan& plan,
    std::string* error,
    std::shared_ptr<PersistentDisplayModeBackend> mode_backend,
    const DisplayDriverRecoveryObservationHooks& hooks) {
    plan = {};
    if (error) error->clear();
    if (!reservation.active() || reservation.dependencies().empty() ||
        request.target_layout.empty() || request.sources.size() != reservation.dependencies().size())
        return fail(error, "plan generation requires an active reservation, a complete target layout, and one choice per source");

    DisplayUninstallTopology baseline;
    if (!reservation.lifecycle().has_restore_baseline ||
        reservation.lifecycle().restore_baseline.topology.empty() ||
        !decode_display_uninstall_topology(reservation.lifecycle().restore_baseline.topology, baseline, error) ||
        !baseline.desktop.has_boot_id)
        return fail(error, "plan generation requires a complete boot-bound CUT baseline");

    DisplayDriverRecoveryTopologyObservation topology_observation;
    const auto topology_dependency = std::find_if(reservation.dependencies().begin(),
        reservation.dependencies().end(), [](const auto& binding) {
            return binding.recovery.identity.kind == DisplayRecoveryKind::Topology;
        });
    const bool has_topology = topology_dependency != reservation.dependencies().end();
    if (has_topology && !reservation.observe_selected_topology(topology_observation, error, hooks)) return false;

    std::vector<uint8_t> current_bytes;
    if (has_topology) current_bytes = topology_observation.current_layout;
    else if (!read_current_layout(baseline, hooks, current_bytes, error)) return false;

    DisplayUninstallTopology current;
    if (!decode_display_uninstall_topology(current_bytes, current, error)) return false;
    std::vector<uint8_t> canonical_target;
    DisplayUninstallTopology target;
    if (!decode_display_uninstall_topology(request.target_layout, target, error) ||
        !encode_display_uninstall_topology(target, canonical_target, error) || canonical_target != request.target_layout ||
        !target.desktop.has_boot_id || target.desktop != baseline.desktop)
        return fail(error, "selected final layout must be canonical and bound to the uninstall login and boot");

    std::vector<std::vector<uint8_t>> trusted_targets{current_bytes};
    if (has_topology) {
        trusted_targets.push_back(topology_observation.baseline_layout);
        if (topology_observation.payload_class == DisplayPrivacyRecoveryPayloadClass::Cvd6) {
            if (!append_snapshot_target(topology_observation.semantics.original,
                    topology_observation.mapping.original, baseline, trusted_targets, error) ||
                !append_snapshot_target(topology_observation.semantics.selected.expected,
                    topology_observation.mapping.expected, baseline, trusted_targets, error)) return false;
            if (topology_observation.semantics.selected.has_pending &&
                !append_snapshot_target(topology_observation.semantics.selected.pending,
                    topology_observation.mapping.pending, baseline, trusted_targets, error)) return false;
        }
    }
    if (std::find(trusted_targets.begin(), trusted_targets.end(), request.target_layout) == trusted_targets.end())
        return fail(error, "selected layout is not an exact current, uninstall-baseline, or mapped CVD6 snapshot");
    if (!exact_current_output_set(target, current, error)) return false;

    std::vector<bool> choice_used(request.sources.size(), false);
    std::vector<DisplayRecoveryCoordinatorDisposition> dispositions;
    dispositions.reserve(reservation.dependencies().size());
    for (const auto& binding : reservation.dependencies()) {
        size_t match = request.sources.size();
        for (size_t i = 0; i < request.sources.size(); ++i) {
            const auto& choice = request.sources[i];
            if (choice.kind == binding.recovery.identity.kind &&
                choice.transaction_id == binding.recovery.identity.transaction_id) {
                if (match != request.sources.size())
                    return fail(error, "source disposition is duplicated for one reserved transaction");
                match = i;
            }
        }
        if (match == request.sources.size() || choice_used[match])
            return fail(error, "every selected CDB1 source requires exactly one explicit disposition");
        const auto disposition = request.sources[match].disposition;
        if (disposition != DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget &&
            disposition != DisplayRecoveryCoordinatorDisposition::PreserveObservedValue)
            return fail(error, "source disposition is unknown");
        choice_used[match] = true;
        dispositions.push_back(disposition);
    }
    if (std::find(choice_used.begin(), choice_used.end(), false) != choice_used.end())
        return fail(error, "a supplied disposition does not belong to a source held by this reservation");

    size_t topology_source_index = SIZE_MAX;
    size_t mode_source_index = SIZE_MAX;
    for (size_t i = 0; i < reservation.dependencies().size(); ++i) {
        const auto kind = reservation.dependencies()[i].recovery.identity.kind;
        if (kind == DisplayRecoveryKind::Topology) topology_source_index = i;
        if (kind == DisplayRecoveryKind::PersistentMode) mode_source_index = i;
    }
    if (topology_source_index != SIZE_MAX) {
        const auto disposition = dispositions[topology_source_index];
        if (disposition == DisplayRecoveryCoordinatorDisposition::PreserveObservedValue) {
            if (request.target_layout != current_bytes)
                return fail(error, "preserved topology disposition must select the exact double-sampled current layout");
        } else {
            if (request.target_layout == current_bytes)
                return fail(error, "a topology restore target equal to current state must use preserve disposition");
            if (request.target_layout != topology_observation.baseline_layout &&
                topology_observation.payload_class != DisplayPrivacyRecoveryPayloadClass::Cvd6)
                return fail(error, "legacy topology evidence permits only the explicit uninstall baseline or current layout");
        }
    } else if (request.target_layout != current_bytes) {
        return fail(error, "without a selected topology transaction the only supported layout target is current state");
    }

    DisplayDriverRecoveryPersistentModeObservation mode_observation;
    if (mode_source_index != SIZE_MAX &&
        !reservation.observe_selected_persistent_mode(mode_observation, error, std::move(mode_backend))) return false;
    if (mode_source_index == SIZE_MAX && !request.mode_targets.empty())
        return fail(error, "mode targets were supplied without a reserved CPM1 source");
    const size_t expected_mode_choices = mode_source_index == SIZE_MAX ? 0 : 2;
    if (request.mode_targets.size() != expected_mode_choices)
        return fail(error, "each reserved CPM1 source requires exactly one explicit runtime and saved-plane target");

    DisplayRecoveryCoordinatorPlan candidate;
    candidate.operation_id = reservation.lifecycle().operation_id;
    candidate.source_decision_id = reservation.compensation().authorization.decision_id;
    candidate.target_layout = request.target_layout;
    if (!claimed_metadata(candidate, error)) return false;
    candidate.sources.reserve(reservation.dependencies().size());
    for (size_t i = 0; i < reservation.dependencies().size(); ++i) {
        DisplayRecoveryCoordinatorSource source;
        source.binding = reservation.dependencies()[i];
        source.disposition = dispositions[i];
        candidate.sources.push_back(std::move(source));
    }

    if (mode_source_index != SIZE_MAX) {
        if (!same_binding(mode_observation.binding, reservation.dependencies()[mode_source_index]) ||
            mode_observation.output_mapping.classification != DisplayRecoveryOutputMappingClass::UniqueBaselineMatch)
            return fail(error, "CPM1 observation is not bound to the exact selected source and CUT baseline");
        uint32_t target_output = UINT32_MAX;
        if (!find_target_output(target, mode_observation.output_mapping,
                mode_observation.semantics.monitor, target_output))
            return fail(error, "selected layout has no unique exact output for the reserved CPM1 transaction");
        auto& source = candidate.sources[mode_source_index];
        source.output_index = target_output;
        source.monitor_interface = mode_observation.semantics.monitor;
        source.monitor_instance = mode_observation.output_mapping.monitor_instance;
        source.target_adapter = mode_observation.output_mapping.target_adapter;
        source.target_id = mode_observation.output_mapping.target_id;

        std::array<bool, 2> plane_seen{};
        for (const auto& choice : request.mode_targets) {
            if (choice.transaction_id != source.binding.recovery.identity.transaction_id || choice.plane > 1 ||
                plane_seen[choice.plane])
                return fail(error, "mode target choice is duplicated, out of range, or bound to another transaction");
            plane_seen[choice.plane] = true;
            const auto& value = choice.value;
            const auto classification = assess_persistent_mode_plane_observation(
                mode_observation.semantics, choice.plane, value);
            if (classification == PersistentModePlaneObservationClass::InvalidEvidence)
                return fail(error, "selected mode target is not a valid complete semantic value");
            if (source.disposition == DisplayRecoveryCoordinatorDisposition::PreserveObservedValue) {
                if (value != mode_observation.observed.planes[choice.plane])
                    return fail(error, "preserve disposition must equal the exact double-sampled mode-plane value");
            } else if (value != mode_observation.semantics.original[choice.plane] &&
                value != mode_observation.observed.planes[choice.plane]) {
                return fail(error, "restore target must be an explicitly selected recorded original or observed current value");
            }
            DisplayRecoveryCoordinatorModeTarget target_mode;
            target_mode.output_index = target_output;
            target_mode.plane = choice.plane;
            target_mode.monitor_interface = source.monitor_interface;
            target_mode.monitor_instance = source.monitor_instance;
            target_mode.target_adapter = source.target_adapter;
            target_mode.target_id = source.target_id;
            target_mode.value = value;
            candidate.mode_targets.push_back(std::move(target_mode));
        }
        if (!plane_seen[0] || !plane_seen[1])
            return fail(error, "both runtime and saved mode planes must be explicitly selected");
        std::sort(candidate.mode_targets.begin(), candidate.mode_targets.end(), [](const auto& left, const auto& right) {
            return left.output_index < right.output_index ||
                (left.output_index == right.output_index && left.plane < right.plane);
        });
    }

    uint32_t previous = 0;
    if (topology_source_index != SIZE_MAX && dispositions[topology_source_index] ==
            DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget)
        append_action(candidate, DisplayRecoveryCoordinatorActionKind::RestoreLayout,
            UINT32_MAX, UINT32_MAX, previous), previous = 1;

    if (mode_source_index != SIZE_MAX) {
        // Restore the saved per-user profile first. If the machine restarts
        // while recovery is pending, the abandoned profile must not be applied again.
        for (const uint32_t plane_index : {1u, 0u}) {
            const auto target_it = std::find_if(candidate.mode_targets.begin(), candidate.mode_targets.end(),
                [plane_index](const auto& value) { return value.plane == plane_index; });
            if (target_it == candidate.mode_targets.end())
                return fail(error, "approved mode plan is missing a required plane target");
            const uint32_t i = static_cast<uint32_t>(target_it - candidate.mode_targets.begin());
            const auto& mode_source = candidate.sources[mode_source_index];
            const bool restore = mode_source.disposition == DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget;
            const auto target_plane = candidate.mode_targets[i].plane;
            if (restore) {
                append_action(candidate, target_plane == 0 ? DisplayRecoveryCoordinatorActionKind::RestoreRuntimeMode
                                                           : DisplayRecoveryCoordinatorActionKind::RestoreSavedMode,
                    static_cast<uint32_t>(mode_source_index), i, previous);
                previous = static_cast<uint32_t>(candidate.actions.size());
            }
            append_action(candidate, target_plane == 0 ? DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode
                                                       : DisplayRecoveryCoordinatorActionKind::VerifySavedMode,
                static_cast<uint32_t>(mode_source_index), i, previous);
            previous = static_cast<uint32_t>(candidate.actions.size());
        }
    }
    if (topology_source_index != SIZE_MAX && dispositions[topology_source_index] ==
            DisplayRecoveryCoordinatorDisposition::PreserveObservedValue) {
        append_action(candidate, DisplayRecoveryCoordinatorActionKind::VerifyLayout,
            static_cast<uint32_t>(topology_source_index), UINT32_MAX, previous);
        previous = static_cast<uint32_t>(candidate.actions.size());
    }
    append_action(candidate, DisplayRecoveryCoordinatorActionKind::VerifyLayout,
        UINT32_MAX, UINT32_MAX, previous);

    if (!reservation.validate_unchanged(error) ||
        !seal_display_recovery_coordinator_plan(candidate, error)) return false;
    plan = std::move(candidate);
    if (error) error->clear();
    return true;
}

HANDLE publish_display_recovery_coordinator_plan(
    DisplayDriverRecoveryReservation& reservation,
    const DisplayRecoveryCoordinatorPlanRequest& request,
    DisplayRecoveryCoordinatorPlan& plan,
    std::string* error,
    std::shared_ptr<PersistentDisplayModeBackend> mode_backend,
    const DisplayDriverRecoveryObservationHooks& hooks) {
    plan = {};
    if (error) error->clear();
    DisplayRecoveryCoordinatorPlan candidate;
    std::vector<uint8_t> bytes;
    if (!build_display_recovery_coordinator_plan(reservation, request, candidate, error,
            std::move(mode_backend), hooks) ||
        !encode_display_recovery_coordinator_plan(candidate, bytes, error) ||
        !reservation.validate_unchanged(error)) return INVALID_HANDLE_VALUE;
    HANDLE store = create_display_recovery_coordinator_store(reservation, bytes, error);
    if (store == INVALID_HANDLE_VALUE) return store;
    plan = std::move(candidate);
    return store;
}

} // namespace chast
