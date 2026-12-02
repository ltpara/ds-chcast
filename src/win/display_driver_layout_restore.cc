#include "win/display_driver_layout_restore.h"
#include "chast/machine_state_security.h"
#include <algorithm>
#include <cfgmgr32.h>

namespace chast {
namespace layout_restore_detail {
using Phase = DisplayDriverCompensationPhase;
bool layout_fail(std::string* error, const char* detail) { if (error) *error = detail; return false; }
bool layout_id(const std::string& value) {
    return value.size() == 32 && std::all_of(value.begin(), value.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
bool layout_context(const DisplayDriverLifecycleState& original, std::string* error) {
    DisplayUninstallTopology before;
    DisplayUninstallDesktopContext current;
    return process_is_elevated_administrator() && decode_display_uninstall_topology(original.restore_baseline.topology, before, error) &&
        before.desktop.has_boot_id && read_display_uninstall_context(current, error) && current == before.desktop &&
        display_uninstall_desktop_ready(current, error);
}
bool layout_binding(const DisplayDriverLifecycleState& original, const DisplayDriverCompensationState& record,
    Phase phase, std::string* error) {
    DisplayUninstallTopology before;
    const auto prior = assess_display_driver_compensation(original, false, record.observation.inventory, record.observation.runtime,
        record.observation.verified_package_sha256, record.observation.ownership, record.observation.topology);
    using Class = DisplayDriverCompensationClass;
    if (record.journal_version != 3 || !layout_id(original.operation_id) || original.operation_id != record.operation_id ||
        !layout_id(record.authorization.decision_id) || record.phase != phase || record.adapter_index != UINT32_MAX ||
        record.sequence < (phase == Phase::OutputsIntent ? 2u : phase == Phase::OutputsDrained ? 3u : phase == Phase::LayoutIntent ? 5u :
            phase == Phase::LayoutConfirmed ? 7u : phase == Phase::RollbackVerified ? 8u : 6u) ||
        record.sequence > kMaxDisplayDriverCompensationFrames ||
        (prior.classification != Class::OutputRestoreRequired && prior.classification != Class::LayoutVerificationRequired) ||
        (phase != Phase::OutputsIntent && phase != Phase::OutputsDrained && !same_virtual_display_inventory(original.baseline, record.observation.inventory)) ||
        !decode_display_uninstall_topology(original.restore_baseline.topology, before, error) ||
        before.desktop.owner_sid != record.authorization.actor_sid || !layout_context(original, error))
        return layout_fail(error, "output/layout recovery must belong to the exact original decision, phase and live desktop");
    return true;
}
bool layout_observation(const DisplayDriverLifecycleState& original, const DisplayDriverCompensationState& record,
    const DisplayDriverCompensationObservation& observed, bool complete_layout, std::string* error) {
    const auto assessed = assess_display_driver_compensation(original, false, observed.inventory, observed.runtime,
        observed.verified_package_sha256, observed.ownership, observed.topology);
    using Class = DisplayDriverCompensationClass;
    if ((assessed.classification != Class::OutputRestoreRequired && assessed.classification != Class::LayoutVerificationRequired) ||
        !same_virtual_display_inventory(original.baseline, observed.inventory) ||
        observed.runtime.size() != original.restore_baseline.adapters.size() ||
        observed.runtime != record.observation.runtime ||
        (complete_layout && assessed.desktop.classification != DisplayUninstallDesktopCheck::MatchesOriginal))
        return layout_fail(error, "output/layout recovery requires all original devices, unchanged runtime and preserved external layout");
    for (size_t i = 0; i < observed.runtime.size(); ++i) {
        const auto& before = original.restore_baseline.adapters[i]; const auto& current = observed.runtime[i];
        if (before.instance != current.instance || (before.status & DN_STARTED) != (current.status & DN_STARTED) ||
            ((before.status | current.status) & (DN_HAS_PROBLEM | DN_NEED_RESTART)) || before.problem || current.problem)
            return layout_fail(error, "output/layout recovery cannot change adapter state or bypass a restart obligation");
    }
    const auto prior = assess_display_uninstall_desktop(original.restore_baseline.topology, record.observation.topology,
        original.baseline.monitor_instances);
    if ((prior.classification != DisplayUninstallDesktopCheck::MatchesOriginal &&
         prior.classification != DisplayUninstallDesktopCheck::OriginalVirtualOutputsMissing) ||
        !std::includes(prior.missing_original_virtual_outputs.begin(), prior.missing_original_virtual_outputs.end(),
            assessed.desktop.missing_original_virtual_outputs.begin(), assessed.desktop.missing_original_virtual_outputs.end()))
        return layout_fail(error, "an output already observed during recovery disappeared");
    return true;
}
bool same_layout_observation(const DisplayDriverCompensationObservation& a, const DisplayDriverCompensationObservation& b) {
    return same_virtual_display_inventory(a.inventory, b.inventory) && a.runtime == b.runtime &&
        same_display_uninstall_topology(a.topology, b.topology) && a.verified_package_sha256 == b.verified_package_sha256 &&
        virtual_display_install_json(a.ownership) == virtual_display_install_json(b.ownership);
}
bool layout_luid(LUID a, LUID b) { return a.LowPart == b.LowPart && a.HighPart == b.HighPart; }
bool layout_route(const DISPLAYCONFIG_PATH_INFO& a, const DISPLAYCONFIG_PATH_INFO& b) {
    return layout_luid(a.sourceInfo.adapterId, b.sourceInfo.adapterId) && a.sourceInfo.id == b.sourceInfo.id &&
        layout_luid(a.targetInfo.adapterId, b.targetInfo.adapterId) && a.targetInfo.id == b.targetInfo.id;
}
bool original_routes_available(const DisplayDriverLifecycleState& original, const DisplayUninstallTopology& wanted,
    const DisplayUninstallTopology& current, std::string* error) {
    display_topology::Snapshot all;
    if (!display_topology::query(all, QDC_ALL_PATHS, error) || all.paths.size() > 4096 || all.modes.size() > 8192)
        return layout_fail(error, "cannot enumerate bounded current routes for exact layout restoration");
    // The all-path query is later than the complete observation. Reconcile its
    // active paths too: a route still existing does not prove another process
    // has not moved an active output since that observation.
    DisplayUninstallTopology active;
    active.desktop = current.desktop;
    for (const auto& candidate : all.paths) if (candidate.flags & DISPLAYCONFIG_PATH_ACTIVE) {
        const auto i = active.layout.paths.size();
        if (i >= current.layout.paths.size() || !layout_route(candidate, current.layout.paths[i]) ||
            candidate.sourceInfo.modeInfoIdx >= all.modes.size() || candidate.targetInfo.modeInfoIdx >= all.modes.size())
            return layout_fail(error, "active route priority or mode availability changed during exact route lookup");
        auto path = candidate;
        path.sourceInfo.modeInfoIdx = static_cast<UINT>(active.layout.modes.size());
        active.layout.modes.push_back(all.modes[candidate.sourceInfo.modeInfoIdx]);
        path.targetInfo.modeInfoIdx = static_cast<UINT>(active.layout.modes.size());
        active.layout.modes.push_back(all.modes[candidate.targetInfo.modeInfoIdx]);
        active.layout.paths.push_back(path);
        active.interfaces.push_back(current.interfaces[i]); active.instances.push_back(current.instances[i]);
    }
    std::vector<uint8_t> current_bytes, active_bytes;
    if (!encode_display_uninstall_topology(current, current_bytes, error) ||
        !encode_display_uninstall_topology(active, active_bytes, error) ||
        assess_display_uninstall_desktop(current_bytes, active_bytes, {}).classification != DisplayUninstallDesktopCheck::MatchesOriginal)
        return layout_fail(error, "an active output's mode, position or priority changed during exact route lookup");
    for (size_t i = 0; i < wanted.layout.paths.size(); ++i) {
        const auto& path = wanted.layout.paths[i];
        const DISPLAYCONFIG_PATH_INFO* selected = nullptr;
        for (const auto& candidate : all.paths) if (layout_route(path, candidate)) {
            if (selected) return layout_fail(error, "the original source/target route is ambiguous");
            selected = &candidate;
        }
        if (!selected || !selected->targetInfo.targetAvailable)
            return layout_fail(error, "an original output route is unavailable; do not create or substitute another output");
        const bool was_active = std::find(current.instances.begin(), current.instances.end(), wanted.instances[i]) != current.instances.end();
        if (((selected->flags & DISPLAYCONFIG_PATH_ACTIVE) != 0) != was_active)
            return layout_fail(error, "active and available output observations disagree");
        std::wstring interface_path, instance, adapter;
        if (!read_available_display_target_identity(*selected, interface_path, instance, error) ||
            interface_path != wanted.interfaces[i] || instance != wanted.instances[i] ||
            !read_display_adapter_instance(selected->targetInfo.adapterId, adapter, error))
            return layout_fail(error, "an original CCD target or adapter no longer has its recorded PnP identity");
        const auto found = std::find_if(original.restore_baseline.adapters.begin(), original.restore_baseline.adapters.end(),
            [&](const auto& runtime) { return runtime.instance == adapter; });
        const bool owned_output = std::binary_search(original.baseline.monitor_instances.begin(), original.baseline.monitor_instances.end(), instance);
        if (owned_output ? found == original.restore_baseline.adapters.end() || !(found->status & DN_STARTED)
                         : found != original.restore_baseline.adapters.end())
            return layout_fail(error, "output routing would touch an external or originally stopped adapter");
    }
    return true;
}
bool observe_layout_effect(const DisplayDriverLifecycleState& original, const DisplayDriverCompensationState& drained,
    const DisplayCompensationObservationReader& read, Phase required_phase, bool layout,
    DisplayDriverCompensationObservation& accepted, std::string* error) {
    accepted = {};
    if (error) error->clear();
    if (!read) return layout_fail(error, "output/layout effects require an independent observation reader");
    if (!layout_binding(original, drained, required_phase, error)) return false;
    DisplayDriverCompensationObservation first, second;
    if (!read(first, error) || !layout_observation(original, drained, first, layout, error) ||
        !read(second, error) || !layout_observation(original, drained, second, layout, error) ||
        !same_layout_observation(first, second) || !layout_context(original, error))
        return layout_fail(error, "original output/layout effects are incomplete, unstable or no longer in the original context");
    accepted = std::move(second);
    return true;
}
} // namespace layout_restore_detail
DisplayLayoutRestoreResult submit_display_driver_layout_restore(const DisplayDriverLifecycleState& original,
    const DisplayDriverCompensationState& intent, const DisplayCompensationObservationReader& revalidate, std::string* error) {
    using namespace layout_restore_detail;
    using Submission = DisplayLayoutRestoreSubmission;
    DisplayLayoutRestoreResult result;
    if (error) error->clear();
    if (!revalidate) { layout_fail(error, "layout restoration requires independent current observations"); return result; }
    if (!layout_binding(original, intent, Phase::LayoutIntent, error)) return result;
    DisplayDriverCompensationObservation first, second;
    DisplayUninstallTopology wanted, current;
    if (!revalidate(first, error) || !layout_observation(original, intent, first, false, error) ||
        !decode_display_uninstall_topology(original.restore_baseline.topology, wanted, error) ||
        !decode_display_uninstall_topology(first.topology, current, error)) {
        if (error && error->empty()) *error = "cannot collect complete layout restoration evidence";
        return result;
    }
    const bool already = assess_display_uninstall_desktop(original.restore_baseline.topology, first.topology,
        original.baseline.monitor_instances).classification == DisplayUninstallDesktopCheck::MatchesOriginal;
    if (!already) {
        if (!original_routes_available(original, wanted, current, error)) return result;
        // VALIDATE never grants permission for an unchecked later APPLY. Use a
        // copy because the OS receives mutable pointers; retain exact originals.
        auto candidate = wanted.layout;
        const auto code = SetDisplayConfig(static_cast<UINT>(candidate.paths.size()), candidate.paths.data(),
            static_cast<UINT>(candidate.modes.size()), candidate.modes.data(), SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG);
        if (code != ERROR_SUCCESS) {
            result.system_error = static_cast<DWORD>(code);
            layout_fail(error, "the original exact layout is not currently valid; do not relax modes or overwrite another layout"); return result;
        }
    }
    if (!revalidate(second, error) || !layout_observation(original, intent, second, false, error) ||
        !same_layout_observation(first, second) || (!already && !original_routes_available(original, wanted, current, error)) ||
        !layout_context(original, error)) {
        layout_fail(error, "layout restoration evidence changed before submission"); return result;
    }
    if (already) { result.submission = Submission::AlreadyRestored; return result; }
    const auto code = SetDisplayConfig(static_cast<UINT>(wanted.layout.paths.size()), wanted.layout.paths.data(),
        static_cast<UINT>(wanted.layout.modes.size()), wanted.layout.modes.data(), SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG);
    result.submission = code == ERROR_SUCCESS ? Submission::Submitted : Submission::SubmissionFailed;
    result.system_error = static_cast<DWORD>(code);
    if (code != ERROR_SUCCESS) layout_fail(error, "layout request failed; independent observation is still required and the request must not be replayed");
    return result;
}
bool observe_display_driver_outputs_restored(const DisplayDriverLifecycleState& original, const DisplayDriverCompensationState& drained,
    const DisplayCompensationObservationReader& read, DisplayDriverCompensationObservation& accepted, std::string* error) {
    return layout_restore_detail::observe_layout_effect(original, drained, read, DisplayDriverCompensationPhase::OutputsDrained, false, accepted, error);
}
bool observe_display_driver_layout_restored(const DisplayDriverLifecycleState& original, const DisplayDriverCompensationState& drained,
    const DisplayCompensationObservationReader& read, DisplayDriverCompensationObservation& accepted, std::string* error) {
    return layout_restore_detail::observe_layout_effect(original, drained, read, DisplayDriverCompensationPhase::LayoutDrained, true, accepted, error);
}
bool observe_display_driver_rollback_restored(const DisplayDriverLifecycleState& original, const DisplayDriverCompensationState& confirmed,
    const DisplayCompensationObservationReader& read, DisplayDriverCompensationObservation& accepted, std::string* error) {
    using Phase = DisplayDriverCompensationPhase;
    accepted = {};
    if ((confirmed.phase != Phase::LayoutConfirmed && confirmed.phase != Phase::RollbackVerified) ||
        !display_desktop_execution_allows_confirmation(confirmed.desktop_execution, true, error))
        return layout_restore_detail::layout_fail(error, "rollback finalization requires a trustworthy confirmed layout");
    return layout_restore_detail::observe_layout_effect(original, confirmed, read, confirmed.phase, true, accepted, error);
}
DisplayLayoutRestoreResult inspect_display_driver_outputs_restore(const DisplayDriverLifecycleState& original,
    const DisplayDriverCompensationState& intent, const DisplayCompensationObservationReader& read, std::string* error) {
    DisplayLayoutRestoreResult result;
    DisplayDriverCompensationObservation accepted;
    if (layout_restore_detail::observe_layout_effect(original, intent, read, DisplayDriverCompensationPhase::OutputsIntent, false, accepted, error))
        result.submission = DisplayLayoutRestoreSubmission::AlreadyRestored;
    return result;
}
} // namespace chast
