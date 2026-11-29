#include "win/display_recovery_semantics.h"
#include <algorithm>

namespace chast {
namespace {
bool same_luid(LUID a, LUID b) {
    return a.HighPart == b.HighPart && a.LowPart == b.LowPart;
}
bool same_interface(const std::wstring& a, const std::wstring& b) {
    return !a.empty() && !b.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}
bool same_rate(DISPLAYCONFIG_RATIONAL a, DISPLAYCONFIG_RATIONAL b) {
    return a.Denominator && b.Denominator &&
        uint64_t(a.Numerator) * b.Denominator == uint64_t(b.Numerator) * a.Denominator;
}
bool integer_rate(DISPLAYCONFIG_RATIONAL value, uint32_t& hz) {
    if (!value.Denominator || !value.Numerator || value.Numerator % value.Denominator) return false;
    hz = value.Numerator / value.Denominator;
    return hz != 0;
}
bool bits_per_pixel(DISPLAYCONFIG_PIXELFORMAT format, DWORD& bits) {
    switch (format) {
    case DISPLAYCONFIG_PIXELFORMAT_8BPP: bits = 8; return true;
    case DISPLAYCONFIG_PIXELFORMAT_16BPP: bits = 16; return true;
    case DISPLAYCONFIG_PIXELFORMAT_24BPP: bits = 24; return true;
    case DISPLAYCONFIG_PIXELFORMAT_32BPP: bits = 32; return true;
    default: return false;
    }
}
bool valid_semantic_topology(const DisplayPrivacyTopologySemantics& topology) {
    if (topology.layout.paths.size() != topology.monitor_interfaces.size() ||
        topology.layout.paths.size() > 64 || topology.layout.modes.size() > 256) return false;
    for (size_t i = 0; i < topology.monitor_interfaces.size(); ++i) {
        const auto& path = topology.layout.paths[i];
        if (topology.monitor_interfaces[i].empty() || !(path.flags & DISPLAYCONFIG_PATH_ACTIVE) ||
            !path.targetInfo.targetAvailable || path.sourceInfo.modeInfoIdx >= topology.layout.modes.size()) return false;
        const auto& source = topology.layout.modes[path.sourceInfo.modeInfoIdx];
        if (source.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE || source.id != path.sourceInfo.id ||
            !same_luid(source.adapterId, path.sourceInfo.adapterId) ||
            !source.sourceMode.width || !source.sourceMode.height) return false;
        if (path.targetInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID) {
            if (path.targetInfo.modeInfoIdx >= topology.layout.modes.size()) return false;
            const auto& target = topology.layout.modes[path.targetInfo.modeInfoIdx];
            if (target.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET || target.id != path.targetInfo.id ||
                !same_luid(target.adapterId, path.targetInfo.adapterId)) return false;
        }
        for (size_t j = 0; j < i; ++j) {
            const auto& prior = topology.layout.paths[j];
            if (same_interface(topology.monitor_interfaces[i], topology.monitor_interfaces[j]) ||
                (path.targetInfo.id == prior.targetInfo.id &&
                    same_luid(path.targetInfo.adapterId, prior.targetInfo.adapterId))) return false;
        }
    }
    return true;
}

enum class SemanticSnapshotIssue {
    None,
    EvidenceMissing,
    Ambiguous,
    IdentityConflict,
};

SemanticSnapshotIssue validate_mapping_snapshot(
    const DisplayPrivacyTopologySemantics& snapshot, size_t& failed_output) {
    failed_output = static_cast<size_t>(-1);
    const auto& layout = snapshot.layout;
    if (layout.paths.size() != snapshot.monitor_interfaces.size() ||
        layout.paths.size() > 64 || layout.modes.size() > 256) {
        return SemanticSnapshotIssue::EvidenceMissing;
    }
    for (size_t i = 0; i < layout.paths.size(); ++i) {
        failed_output = i;
        const auto& path = layout.paths[i];
        const auto& monitor = snapshot.monitor_interfaces[i];
        if (monitor.empty() || monitor.size() >= 128 || monitor.find(L'\0') != std::wstring::npos ||
            !(path.flags & DISPLAYCONFIG_PATH_ACTIVE) || !path.targetInfo.targetAvailable ||
            path.sourceInfo.modeInfoIdx >= layout.modes.size())
            return SemanticSnapshotIssue::EvidenceMissing;
        const auto& source = layout.modes[path.sourceInfo.modeInfoIdx];
        if (source.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE || source.id != path.sourceInfo.id ||
            !same_luid(source.adapterId, path.sourceInfo.adapterId) ||
            !source.sourceMode.width || !source.sourceMode.height)
            return SemanticSnapshotIssue::EvidenceMissing;
        if (path.targetInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID) {
            if (path.targetInfo.modeInfoIdx >= layout.modes.size())
                return SemanticSnapshotIssue::EvidenceMissing;
            const auto& target = layout.modes[path.targetInfo.modeInfoIdx];
            if (target.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET || target.id != path.targetInfo.id ||
                !same_luid(target.adapterId, path.targetInfo.adapterId))
                return SemanticSnapshotIssue::EvidenceMissing;
        }
        for (size_t j = 0; j < i; ++j) {
            const auto& prior = layout.paths[j];
            const bool same_monitor = same_interface(monitor, snapshot.monitor_interfaces[j]);
            const bool same_target = path.targetInfo.id == prior.targetInfo.id &&
                same_luid(path.targetInfo.adapterId, prior.targetInfo.adapterId);
            if (same_monitor && same_target) return SemanticSnapshotIssue::Ambiguous;
            if (same_monitor || same_target) return SemanticSnapshotIssue::IdentityConflict;
        }
    }
    failed_output = static_cast<size_t>(-1);
    return SemanticSnapshotIssue::None;
}

SemanticSnapshotIssue validate_uninstall_mapping_evidence(
    const DisplayUninstallTopology& uninstall, size_t& failed_output) {
    failed_output = static_cast<size_t>(-1);
    const auto count = uninstall.layout.paths.size();
    if (!uninstall.desktop.has_boot_id || uninstall.desktop.owner_sid.empty() ||
        !uninstall.desktop.authentication_id || count == 0 || count > 64 ||
        count != uninstall.interfaces.size() || count != uninstall.instances.size() ||
        !display_topology::valid(uninstall.layout))
        return SemanticSnapshotIssue::EvidenceMissing;
    for (size_t i = 0; i < count; ++i) {
        failed_output = i;
        if (uninstall.interfaces[i].empty() || uninstall.interfaces[i].size() >= 128 ||
            uninstall.interfaces[i].find(L'\0') != std::wstring::npos ||
            uninstall.instances[i].empty() || uninstall.instances[i].size() >= 200 ||
            uninstall.instances[i].find(L'\0') != std::wstring::npos)
            return SemanticSnapshotIssue::EvidenceMissing;
        const auto& path = uninstall.layout.paths[i];
        for (size_t j = 0; j < i; ++j) {
            const bool same_monitor = same_interface(uninstall.interfaces[i], uninstall.interfaces[j]);
            const bool same_target = path.targetInfo.id == uninstall.layout.paths[j].targetInfo.id &&
                same_luid(path.targetInfo.adapterId, uninstall.layout.paths[j].targetInfo.adapterId);
            const bool same_instance = same_interface(uninstall.instances[i], uninstall.instances[j]);
            if ((same_monitor && same_target) || same_instance)
                return SemanticSnapshotIssue::Ambiguous;
            if (same_monitor || same_target)
                return SemanticSnapshotIssue::IdentityConflict;
        }
    }
    failed_output = static_cast<size_t>(-1);
    return SemanticSnapshotIssue::None;
}

DisplayRecoveryTopologyMappingClass mapping_class_for_issue(SemanticSnapshotIssue issue) {
    using Class = DisplayRecoveryTopologyMappingClass;
    switch (issue) {
    case SemanticSnapshotIssue::Ambiguous: return Class::Ambiguous;
    case SemanticSnapshotIssue::IdentityConflict: return Class::IdentityConflict;
    case SemanticSnapshotIssue::EvidenceMissing:
    case SemanticSnapshotIssue::None: return Class::EvidenceMissing;
    }
    return Class::EvidenceMissing;
}
} // namespace

DisplayRecoveryOutputMapping map_persistent_mode_output_to_uninstall(
    const PersistentDisplayModeSemantics& mode,
    const DisplayUninstallTopology& uninstall) {
    using Class = DisplayRecoveryOutputMappingClass;
    DisplayRecoveryOutputMapping result;
    if (mode.device.empty() || mode.monitor.empty()) return result;

    // Duplicate interfaces are ambiguous even when malformed evidence gives
    // them different target tuples. Preserve that distinction before running
    // the general CUT2 structural validator.
    if (uninstall.layout.paths.size() == uninstall.interfaces.size() &&
        uninstall.layout.paths.size() == uninstall.instances.size()) {
        for (size_t i = 0; i < uninstall.interfaces.size(); ++i) {
            if (uninstall.interfaces[i].empty() || uninstall.instances[i].empty()) return result;
            for (size_t j = 0; j < i; ++j) {
                if (same_interface(uninstall.interfaces[i], uninstall.interfaces[j]) ||
                    same_interface(uninstall.instances[i], uninstall.instances[j])) {
                    result.classification = Class::Ambiguous;
                    return result;
                }
            }
        }
    }

    size_t failed_output = static_cast<size_t>(-1);
    switch (validate_uninstall_mapping_evidence(uninstall, failed_output)) {
    case SemanticSnapshotIssue::None:
        break;
    case SemanticSnapshotIssue::Ambiguous:
        result.classification = Class::Ambiguous;
        return result;
    case SemanticSnapshotIssue::IdentityConflict:
        result.classification = Class::IdentityConflict;
        return result;
    case SemanticSnapshotIssue::EvidenceMissing:
        return result;
    }

    size_t uninstall_index = static_cast<size_t>(-1);
    size_t interface_matches = 0;
    for (size_t i = 0; i < uninstall.interfaces.size(); ++i) {
        if (!same_interface(mode.monitor, uninstall.interfaces[i])) continue;
        ++interface_matches;
        uninstall_index = i;
    }
    if (interface_matches > 1) {
        result.classification = Class::Ambiguous;
        return result;
    }
    if (!interface_matches) {
        result.classification = Class::ModeOutputMissingFromUninstallBaseline;
        return result;
    }

    const auto& path = uninstall.layout.paths[uninstall_index];
    if (!same_luid(mode.adapter, path.targetInfo.adapterId)) {
        result.classification = Class::IdentityConflict;
        return result;
    }
    result.uninstall_output_index = uninstall_index;
    result.monitor_instance = uninstall.instances[uninstall_index];
    result.target_adapter = path.targetInfo.adapterId;
    result.target_id = path.targetInfo.id;
    result.classification = Class::UniqueBaselineMatch;
    return result;
}

DisplayRecoveryOutputMapping map_persistent_mode_output(
    const PersistentDisplayModeSemantics& mode,
    const DisplayUninstallTopology& uninstall,
    const DisplayPrivacyRecoverySemantics& topology) {
    using Class = DisplayRecoveryOutputMappingClass;
    const auto baseline = map_persistent_mode_output_to_uninstall(mode, uninstall);
    if (baseline.classification != Class::UniqueBaselineMatch) return baseline;
    if (topology.format_version != 6 ||
        !valid_semantic_topology(topology.original) ||
        !valid_semantic_topology(topology.selected.expected) ||
        (topology.selected.has_pending && !valid_semantic_topology(topology.selected.pending)))
        return {};

    bool found_in_topology = false;
    bool conflicting_topology_identity = false;
    const auto inspect = [&](const DisplayPrivacyTopologySemantics& snapshot) {
        for (size_t i = 0; i < snapshot.layout.paths.size(); ++i) {
            const auto& path = snapshot.layout.paths[i];
            const bool same_path_interface = same_interface(mode.monitor, snapshot.monitor_interfaces[i]);
            const bool same_target = same_luid(baseline.target_adapter, path.targetInfo.adapterId) &&
                baseline.target_id == path.targetInfo.id;
            if (same_path_interface || same_target) {
                if (!same_path_interface || !same_target) conflicting_topology_identity = true;
                else found_in_topology = true;
            }
        }
    };
    inspect(topology.original);
    inspect(topology.selected.expected);
    if (topology.selected.has_pending) inspect(topology.selected.pending);
    if (conflicting_topology_identity) {
        DisplayRecoveryOutputMapping result;
        result.classification = Class::IdentityConflict;
        return result;
    }
    auto result = baseline;
    result.classification = found_in_topology ? Class::UniqueOutputMatch : Class::NotPresentInTopologyTransaction;
    return result;
}

DisplayRecoveryTopologyMapping map_display_privacy_topology_to_uninstall(
    const DisplayUninstallTopology& uninstall,
    const DisplayPrivacyRecoverySemantics& topology) {
    using Class = DisplayRecoveryTopologyMappingClass;
    DisplayRecoveryTopologyMapping result;
    size_t failed_output = static_cast<size_t>(-1);
    const auto uninstall_issue = validate_uninstall_mapping_evidence(uninstall, failed_output);
    if (uninstall_issue != SemanticSnapshotIssue::None) {
        result.classification = mapping_class_for_issue(uninstall_issue);
        result.failed_output_index = failed_output;
        return result;
    }
    if (topology.format_version != 6) return result;

    const auto map_snapshot = [&](const DisplayPrivacyTopologySemantics& snapshot, uint32_t snapshot_index,
        std::vector<DisplayRecoveryTopologyOutputBinding>& bindings) -> bool {
        size_t bad_output = static_cast<size_t>(-1);
        const auto issue = validate_mapping_snapshot(snapshot, bad_output);
        if (issue != SemanticSnapshotIssue::None) {
            result.classification = mapping_class_for_issue(issue);
            result.failed_snapshot = snapshot_index;
            result.failed_output_index = bad_output;
            return false;
        }
        std::vector<DisplayRecoveryTopologyOutputBinding> candidate;
        candidate.reserve(snapshot.layout.paths.size());
        for (size_t i = 0; i < snapshot.layout.paths.size(); ++i) {
            const auto& recovery_path = snapshot.layout.paths[i];
            size_t exact_matches = 0;
            size_t interface_matches = 0;
            size_t target_matches = 0;
            size_t matched_index = static_cast<size_t>(-1);
            for (size_t j = 0; j < uninstall.layout.paths.size(); ++j) {
                const auto& baseline_path = uninstall.layout.paths[j];
                const bool same_monitor = same_interface(snapshot.monitor_interfaces[i], uninstall.interfaces[j]);
                const bool same_target = same_luid(recovery_path.targetInfo.adapterId, baseline_path.targetInfo.adapterId) &&
                    recovery_path.targetInfo.id == baseline_path.targetInfo.id;
                if (same_monitor) ++interface_matches;
                if (same_target) ++target_matches;
                if (same_monitor && same_target) {
                    ++exact_matches;
                    matched_index = j;
                }
            }
            if (exact_matches > 1) {
                result.classification = Class::Ambiguous;
                result.failed_snapshot = snapshot_index;
                result.failed_output_index = i;
                return false;
            }
            if (exact_matches == 1 && (interface_matches != 1 || target_matches != 1)) {
                result.classification = Class::IdentityConflict;
                result.failed_snapshot = snapshot_index;
                result.failed_output_index = i;
                return false;
            }
            if (exact_matches == 0) {
                result.classification = (interface_matches || target_matches)
                    ? Class::IdentityConflict : Class::OutputMissingFromUninstallBaseline;
                result.failed_snapshot = snapshot_index;
                result.failed_output_index = i;
                return false;
            }

            const auto& baseline_path = uninstall.layout.paths[matched_index];
            DisplayRecoveryTopologyOutputBinding binding;
            binding.recovery_output_index = i;
            binding.uninstall_output_index = matched_index;
            binding.monitor_interface = snapshot.monitor_interfaces[i];
            binding.monitor_instance = uninstall.instances[matched_index];
            binding.target_adapter = recovery_path.targetInfo.adapterId;
            binding.target_id = recovery_path.targetInfo.id;
            binding.recovery_source_adapter = recovery_path.sourceInfo.adapterId;
            binding.recovery_source_id = recovery_path.sourceInfo.id;
            binding.uninstall_source_adapter = baseline_path.sourceInfo.adapterId;
            binding.uninstall_source_id = baseline_path.sourceInfo.id;
            candidate.push_back(std::move(binding));
        }
        bindings = std::move(candidate);
        return true;
    };

    if (!map_snapshot(topology.original, 0, result.original) ||
        !map_snapshot(topology.selected.expected, 1, result.expected) ||
        (topology.selected.has_pending && !map_snapshot(topology.selected.pending, 2, result.pending))) {
        result.original.clear();
        result.expected.clear();
        result.pending.clear();
        return result;
    }
    result.has_pending = topology.selected.has_pending;
    result.classification = Class::Complete;
    return result;
}

namespace {
bool valid_semantic_mode_value(const PersistentModeSemanticValue& value) {
    constexpr uint32_t required_fields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
    constexpr uint32_t allowed_fields = required_fields | DM_POSITION | DM_DISPLAYORIENTATION |
        DM_DISPLAYFLAGS | DM_DISPLAYFIXEDOUTPUT;
    if ((value.fields & required_fields) != required_fields || (value.fields & ~allowed_fields) ||
        !value.width || value.width > 16384 || !value.height || value.height > 16384 ||
        !value.refresh_hz || value.refresh_hz > 1000 || !value.bits_per_pixel || value.bits_per_pixel > 128 ||
        ((value.fields & DM_DISPLAYORIENTATION) && value.orientation > DMDO_270))
        return false;
    return ((value.fields & DM_POSITION) || (!value.position_x && !value.position_y)) &&
        ((value.fields & DM_DISPLAYORIENTATION) || !value.orientation) &&
        ((value.fields & DM_DISPLAYFLAGS) || !value.display_flags) &&
        ((value.fields & DM_DISPLAYFIXEDOUTPUT) || !value.fixed_output);
}
} // namespace

PersistentModePlaneObservationClass assess_persistent_mode_plane_observation(
    const PersistentDisplayModeSemantics& mode, uint32_t plane,
    const PersistentModeSemanticValue& observed) {
    using Class = PersistentModePlaneObservationClass;
    if (mode.device.empty() || mode.monitor.empty() || plane >= mode.original.size() ||
        !valid_semantic_mode_value(mode.original[plane]) ||
        !valid_semantic_mode_value(mode.wanted[plane]) || !valid_semantic_mode_value(observed))
        return Class::InvalidEvidence;
    const bool original = observed == mode.original[plane];
    const bool wanted = observed == mode.wanted[plane];
    if (original && wanted) return Class::MatchesOriginalAndWanted;
    if (original) return Class::MatchesOriginal;
    if (wanted) return Class::MatchesWanted;
    return Class::MatchesNeither;
}

DisplayRecoveryModeCompatibility assess_persistent_runtime_mode_compatibility(
    const PersistentDisplayModeSemantics& mode,
    const DisplayUninstallTopology& uninstall,
    const DisplayRecoveryOutputMapping& mapping,
    const std::wstring& target_monitor_interface,
    const DISPLAYCONFIG_PATH_INFO& path,
    const std::vector<DISPLAYCONFIG_MODE_INFO>& modes) {
    using Class = DisplayRecoveryModeCompatibilityClass;
    DisplayRecoveryModeCompatibility result;
    if (mode.device.empty() || mode.monitor.empty() || !valid_semantic_mode_value(mode.original[0]) ||
        (mapping.classification != DisplayRecoveryOutputMappingClass::UniqueBaselineMatch &&
         mapping.classification != DisplayRecoveryOutputMappingClass::UniqueOutputMatch &&
         mapping.classification != DisplayRecoveryOutputMappingClass::NotPresentInTopologyTransaction) ||
        mapping.uninstall_output_index >= uninstall.layout.paths.size() ||
        uninstall.layout.paths.size() != uninstall.interfaces.size() ||
        uninstall.layout.paths.size() != uninstall.instances.size() ||
        !(path.flags & DISPLAYCONFIG_PATH_ACTIVE) || !path.targetInfo.targetAvailable ||
        path.sourceInfo.modeInfoIdx >= modes.size()) return result;
    const auto& original_path = uninstall.layout.paths[mapping.uninstall_output_index];
    if (!display_topology::valid(uninstall.layout) ||
        !same_interface(mode.monitor, uninstall.interfaces[mapping.uninstall_output_index]) ||
        mapping.monitor_instance != uninstall.instances[mapping.uninstall_output_index] ||
        !same_interface(mode.monitor, target_monitor_interface) ||
        !same_luid(mode.adapter, original_path.targetInfo.adapterId) ||
        !same_luid(mode.adapter, path.targetInfo.adapterId) ||
        original_path.targetInfo.id != path.targetInfo.id) {
        result.classification = Class::IdentityConflict;
        return result;
    }

    const auto& source = modes[path.sourceInfo.modeInfoIdx];
    if (source.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE || source.id != path.sourceInfo.id ||
        !same_luid(source.adapterId, path.sourceInfo.adapterId) ||
        !source.sourceMode.width || !source.sourceMode.height) return result;
    if (source.sourceMode.width != mode.original[0].width)
        result.conflicting_fields |= DisplayRecoveryModeWidth;
    if (source.sourceMode.height != mode.original[0].height)
        result.conflicting_fields |= DisplayRecoveryModeHeight;

    DWORD layout_bpp = 0;
    if (!bits_per_pixel(source.sourceMode.pixelFormat, layout_bpp))
        result.unverified_fields |= DisplayRecoveryModePixelFormat;
    else if (layout_bpp != mode.original[0].bits_per_pixel)
        result.conflicting_fields |= DisplayRecoveryModePixelFormat;

    uint32_t path_hz = 0;
    bool refresh_known = integer_rate(path.targetInfo.refreshRate, path_hz);
    if (path.targetInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID) {
        if (path.targetInfo.modeInfoIdx >= modes.size()) return result;
        const auto& target = modes[path.targetInfo.modeInfoIdx];
        if (target.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET || target.id != path.targetInfo.id ||
            !same_luid(target.adapterId, path.targetInfo.adapterId)) return result;
        const auto signal_rate = target.targetMode.targetVideoSignalInfo.vSyncFreq;
        uint32_t signal_hz = 0;
        if (!integer_rate(signal_rate, signal_hz) || !refresh_known ||
            !same_rate(path.targetInfo.refreshRate, signal_rate) || path_hz != signal_hz) {
            refresh_known = false;
        }
    }
    if (!refresh_known) result.unverified_fields |= DisplayRecoveryModeRefresh;
    else if (path_hz != mode.original[0].refresh_hz)
        result.conflicting_fields |= DisplayRecoveryModeRefresh;

    if (result.conflicting_fields) result.classification = Class::Conflict;
    else if (result.unverified_fields) result.classification = Class::InsufficientEvidence;
    else result.classification = Class::Compatible;
    return result;
}

DisplayRecoveryModeCandidateMatrix assess_persistent_runtime_mode_candidates(
    const PersistentDisplayModeSemantics& mode,
    const DisplayUninstallTopology& uninstall,
    const DisplayPrivacyRecoverySemantics& topology) {
    DisplayRecoveryModeCandidateMatrix result;
    result.output_mapping = map_persistent_mode_output(mode, uninstall, topology);
    result.topology_mapping = map_display_privacy_topology_to_uninstall(uninstall, topology);
    if (result.topology_mapping.classification != DisplayRecoveryTopologyMappingClass::Complete ||
        (result.output_mapping.classification != DisplayRecoveryOutputMappingClass::UniqueOutputMatch &&
         result.output_mapping.classification != DisplayRecoveryOutputMappingClass::NotPresentInTopologyTransaction))
        return result;

    const size_t uninstall_index = result.output_mapping.uninstall_output_index;
    if (uninstall_index >= uninstall.layout.paths.size()) return result;
    DisplayRecoveryModeCandidate baseline;
    baseline.kind = DisplayRecoveryModeCandidateKind::UninstallBaseline;
    baseline.output_present = true;
    baseline.candidate_output_index = uninstall_index;
    baseline.compatibility = assess_persistent_runtime_mode_compatibility(mode, uninstall,
        result.output_mapping, uninstall.interfaces[uninstall_index], uninstall.layout.paths[uninstall_index],
        uninstall.layout.modes);
    result.candidates.push_back(baseline);

    bool found_in_topology = false;
    const auto append_snapshot = [&](DisplayRecoveryModeCandidateKind kind,
        const DisplayPrivacyTopologySemantics& snapshot,
        const std::vector<DisplayRecoveryTopologyOutputBinding>& bindings) {
        DisplayRecoveryModeCandidate candidate;
        candidate.kind = kind;
        const DisplayRecoveryTopologyOutputBinding* match = nullptr;
        for (const auto& binding : bindings) {
            if (binding.uninstall_output_index != uninstall_index) continue;
            if (match) return false;
            match = &binding;
        }
        if (match) {
            if (match->recovery_output_index >= snapshot.layout.paths.size() ||
                match->monitor_interface.empty() ||
                !same_interface(match->monitor_interface, mode.monitor)) return false;
            found_in_topology = true;
            candidate.output_present = true;
            candidate.candidate_output_index = match->recovery_output_index;
            candidate.compatibility = assess_persistent_runtime_mode_compatibility(mode, uninstall,
                result.output_mapping, snapshot.monitor_interfaces[match->recovery_output_index],
                snapshot.layout.paths[match->recovery_output_index], snapshot.layout.modes);
        }
        result.candidates.push_back(candidate);
        return true;
    };

    if (!append_snapshot(DisplayRecoveryModeCandidateKind::TopologyOriginal,
            topology.original, result.topology_mapping.original) ||
        !append_snapshot(DisplayRecoveryModeCandidateKind::TopologyExpected,
            topology.selected.expected, result.topology_mapping.expected) ||
        (topology.selected.has_pending && !append_snapshot(DisplayRecoveryModeCandidateKind::TopologyPending,
            topology.selected.pending, result.topology_mapping.pending))) {
        result.candidates.clear();
        return result;
    }
    if ((result.output_mapping.classification == DisplayRecoveryOutputMappingClass::UniqueOutputMatch) !=
        found_in_topology) {
        result.candidates.clear();
        result.output_mapping.classification = DisplayRecoveryOutputMappingClass::IdentityConflict;
        return result;
    }
    result.mapping_complete = true;
    return result;
}
} // namespace chast
