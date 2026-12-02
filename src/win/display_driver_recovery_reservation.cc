#define NOMINMAX
#include "win/display_driver_recovery_reservation.h"
#include "win/display_change_lease.h"
#include "win/display_driver_pending.h"
#include "win/display_recovery_identity.h"
#include "win/display_recovery_semantics.h"
#include "win/display_topology_store.h"
#include "chast/machine_state_security.h"
#include <windows.h>
#include <algorithm>
#include <utility>

namespace chast {
namespace {
bool reservation_fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}
struct DependencyHandle {
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE binding_file = INVALID_HANDLE_VALUE;
    DisplayRecoveryKind kind{};
    std::string transaction_id;
    DisplayDriverRecoveryBinding binding;
};

bool same_record_chain(const std::vector<DisplayTopologyRecord>& left,
    const std::vector<DisplayTopologyRecord>& right) {
    if (left.size() != right.size()) return false;
    for (size_t i = 0; i < left.size(); ++i)
        if (left[i].kind != right[i].kind || left[i].payload != right[i].payload) return false;
    return true;
}

bool selected_path(const std::wstring& path, const std::string& transaction_id, std::string* error) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD code = GetLastError();
        const bool absent = code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
        if (absent && transaction_id.empty()) return true;
        if (absent) return reservation_fail(error, "selected desktop recovery journal is absent");
        return reservation_fail(error, "cannot inspect a fixed desktop recovery journal");
    }
    if (transaction_id.empty()) return reservation_fail(error, "an unselected desktop recovery journal remains pending");
    if (attributes & FILE_ATTRIBUTE_DIRECTORY) return reservation_fail(error, "desktop recovery journal path is not a file");
    return true;
}

bool validate_dependency(HANDLE file, const std::wstring& path, DisplayRecoveryKind kind,
    const std::string& transaction_id, HANDLE lifecycle, HANDLE compensation,
    const std::string& operation_id, const std::string& decision_id,
    const DisplayDriverRecoveryReservation& reservation,
    DisplayDriverRecoveryBinding& binding, std::string* error) {
    std::vector<DisplayTopologyRecord> records;
    bool partial = false;
    DisplayRecoveryIdentity identity;
    bool identified = false;
    if (!validate_display_topology_store_handle(file, path, error) ||
        !load_display_topology_records(file, records, &partial, error) || partial || records.empty() ||
        !read_display_recovery_identity(records, kind, identity, identified, error) || !identified ||
        identity.transaction_id != transaction_id || records.back().kind == DisplayTopologyRecordKind::Terminal ||
        !validate_display_recovery_context(records, kind, error)) {
        if (error && error->empty())
            *error = "selected desktop journal is not a complete, active, context-bound transaction";
        return false;
    }
    return validate_display_driver_recovery_binding(reservation, lifecycle, compensation, file, kind, operation_id,
        decision_id, transaction_id, true, binding, error);
}
} // namespace

struct DisplayDriverRecoveryReservation::Impl {
    HANDLE lifecycle_file = INVALID_HANDLE_VALUE;
    HANDLE compensation_file = INVALID_HANDLE_VALUE;
    DisplayDriverLifecycleState lifecycle_state;
    DisplayDriverCompensationState compensation_state;
    std::vector<DependencyHandle> dependency_handles;
    std::vector<DisplayDriverRecoveryBinding> dependency_bindings;
    std::unique_ptr<DisplayChangeLease> lease;

    ~Impl() {
        // Keep the topology exclusion until all journal handles are closed, so
        // a new transaction cannot slip into the small release interval.
        for (auto& dependency : dependency_handles) {
            if (dependency.binding_file != INVALID_HANDLE_VALUE) CloseHandle(dependency.binding_file);
            if (dependency.file != INVALID_HANDLE_VALUE) CloseHandle(dependency.file);
        }
        dependency_handles.clear();
        if (compensation_file != INVALID_HANDLE_VALUE) CloseHandle(compensation_file);
        if (lifecycle_file != INVALID_HANDLE_VALUE) CloseHandle(lifecycle_file);
        lease.reset();
    }
};

DisplayDriverRecoveryReservation::DisplayDriverRecoveryReservation() : impl_(std::make_unique<Impl>()) {}
DisplayDriverRecoveryReservation::~DisplayDriverRecoveryReservation() = default;

bool DisplayDriverRecoveryReservation::owns_dependency(HANDLE lifecycle, HANDLE compensation, HANDLE recovery,
    DisplayRecoveryKind kind, const std::string& operation_id, const std::string& transaction_id) const {
    if (!impl_ || impl_->lifecycle_file != lifecycle || impl_->compensation_file != compensation ||
        impl_->lifecycle_state.operation_id != operation_id || operation_id.empty() || transaction_id.empty()) return false;
    return std::any_of(impl_->dependency_handles.begin(), impl_->dependency_handles.end(),
        [&](const DependencyHandle& dependency) {
            return dependency.file == recovery && dependency.binding_file != INVALID_HANDLE_VALUE &&
                dependency.kind == kind && dependency.transaction_id == transaction_id;
        });
}
bool DisplayDriverRecoveryReservation::owns_lifecycle(HANDLE lifecycle, const std::string& operation_id) const {
    return impl_ && impl_->lifecycle_file == lifecycle && lifecycle != INVALID_HANDLE_VALUE &&
        impl_->lifecycle_state.operation_id == operation_id && !operation_id.empty();
}

std::unique_ptr<DisplayDriverRecoveryReservation> DisplayDriverRecoveryReservation::prepare(
    const std::string& operation_id, const DisplayDriverRecoverySelection& selection, std::string* error) {
    if (error) error->clear();
    if (operation_id.empty() || (selection.topology_transaction_id.empty() &&
        selection.persistent_mode_transaction_id.empty()) || !process_is_elevated_administrator()) {
        reservation_fail(error, "recovery reservation requires an administrator, explicit operation and at least one dependency ID");
        return {};
    }
    if (!display_driver_finalization_record_disk_idle(error) || !display_driver_command_disk_idle(error)) return {};

    auto reservation = std::unique_ptr<DisplayDriverRecoveryReservation>(new DisplayDriverRecoveryReservation);
    auto& held = *reservation->impl_;
    held.lifecycle_file = open_display_driver_lifecycle_store(display_driver_lifecycle_pending_path(), operation_id, error);
    if (held.lifecycle_file == INVALID_HANDLE_VALUE ||
        !load_display_driver_lifecycle_store(held.lifecycle_file, held.lifecycle_state, error)) return {};
    if (!held.lifecycle_state.has_restore_baseline ||
        (held.lifecycle_state.phase != DisplayDriverLifecyclePhase::StopConfirmed &&
         held.lifecycle_state.phase != DisplayDriverLifecyclePhase::RemoveIntent)) {
        reservation_fail(error, "recovery reservation requires the exact confirmed-stop lifecycle with a complete baseline");
        return {};
    }
    held.compensation_file = open_display_driver_compensation_store(*reservation, held.lifecycle_file, operation_id, error);
    if (held.compensation_file == INVALID_HANDLE_VALUE ||
        !load_display_driver_compensation_store(held.compensation_file, held.lifecycle_file,
            held.compensation_state, error)) return {};
    if (held.compensation_state.journal_version != 3 || held.compensation_state.authorization.decision_id.empty()) {
        reservation_fail(error, "recovery reservation requires the original durable CDC3 decision");
        return {};
    }

    const auto add_dependency = [&](DisplayRecoveryKind kind, const std::wstring& path,
        const std::string& transaction_id) -> bool {
        if (!selected_path(path, transaction_id, error)) return false;
        if (transaction_id.empty()) return true;
        DependencyHandle dependency;
        dependency.kind = kind;
        dependency.transaction_id = transaction_id;
        const auto binding_path = display_driver_compensation_pending_path() + L".reference-" +
            std::wstring(operation_id.begin(), operation_id.end()) + L"-" +
            std::wstring(transaction_id.begin(), transaction_id.end());
        dependency.binding_file = CreateFileW(binding_path.c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (dependency.binding_file == INVALID_HANDLE_VALUE) {
            reservation_fail(error, "cannot exclusively retain the selected immutable CDB1 binding");
            return false;
        }
        dependency.file = open_display_topology_store(path, error);
        if (dependency.file == INVALID_HANDLE_VALUE) {
            if (dependency.file != INVALID_HANDLE_VALUE) CloseHandle(dependency.file);
            CloseHandle(dependency.binding_file);
            return false;
        }
        held.dependency_handles.push_back(std::move(dependency));
        auto& retained = held.dependency_handles.back();
        if (!validate_dependency(retained.file, path, kind, transaction_id, held.lifecycle_file,
                held.compensation_file, operation_id, held.compensation_state.authorization.decision_id,
                *reservation, retained.binding, error)) return false;
        held.dependency_bindings.push_back(retained.binding);
        return true;
    };

    // Fixed lock order is part of the acquisition protocol: source lifecycle,
    // source decision, topology journal, persistent-mode journal, then gate.
    if (!add_dependency(DisplayRecoveryKind::Topology, display_topology_store_path(),
            selection.topology_transaction_id) ||
        !add_dependency(DisplayRecoveryKind::PersistentMode, display_persistent_mode_store_path(),
            selection.persistent_mode_transaction_id)) return {};

    held.lease = DisplayChangeLease::topology_for_driver_recovery_coordination(error);
    if (!held.lease) return {};

    // The gate now excludes new owners. Re-read every bound dependency while
    // retaining all exclusive file handles before publishing this reservation.
    DisplayDriverLifecycleState lifecycle_now;
    DisplayDriverCompensationState compensation_now;
    if (!load_display_driver_lifecycle_store(held.lifecycle_file, lifecycle_now, error) ||
        !load_display_driver_compensation_store(held.compensation_file, held.lifecycle_file, compensation_now, error) ||
        lifecycle_now.operation_id != held.lifecycle_state.operation_id ||
        lifecycle_now.phase != held.lifecycle_state.phase ||
        compensation_now.operation_id != held.compensation_state.operation_id ||
        compensation_now.sequence != held.compensation_state.sequence ||
        compensation_now.authorization.decision_id != held.compensation_state.authorization.decision_id) {
        reservation_fail(error, "source lifecycle or compensation decision changed during reservation acquisition");
        return {};
    }
    for (auto& dependency : held.dependency_handles) {
        DisplayDriverRecoveryBinding current;
        if (!validate_dependency(dependency.file,
                dependency.kind == DisplayRecoveryKind::Topology ? display_topology_store_path() : display_persistent_mode_store_path(),
                dependency.kind, dependency.transaction_id, held.lifecycle_file, held.compensation_file,
                operation_id, held.compensation_state.authorization.decision_id, *reservation, current, error) ||
            current.recovery != dependency.binding.recovery ||
            current.compensation_sequence != dependency.binding.compensation_sequence) {
            if (error && error->empty())
                *error = "a desktop dependency binding changed while acquiring the coordinated reservation";
            return {};
        }
    }
    return reservation;
}

const DisplayDriverLifecycleState& DisplayDriverRecoveryReservation::lifecycle() const {
    return impl_->lifecycle_state;
}
const DisplayDriverCompensationState& DisplayDriverRecoveryReservation::compensation() const {
    return impl_->compensation_state;
}
const std::vector<DisplayDriverRecoveryBinding>& DisplayDriverRecoveryReservation::dependencies() const {
    return impl_->dependency_bindings;
}
bool DisplayDriverRecoveryReservation::active() const {
    return impl_ && impl_->lease && impl_->lifecycle_file != INVALID_HANDLE_VALUE &&
        impl_->compensation_file != INVALID_HANDLE_VALUE;
}
bool DisplayDriverRecoveryReservation::observe_selected_persistent_mode(
    DisplayDriverRecoveryPersistentModeObservation& observation, std::string* error,
    std::shared_ptr<PersistentDisplayModeBackend> backend) {
    observation = {};
    if (error) error->clear();
    if (!impl_ || !impl_->lease)
        return reservation_fail(error, "persistent mode observation requires a live joint recovery reservation");
    auto& held = *impl_;
    auto dependency = std::find_if(held.dependency_handles.begin(), held.dependency_handles.end(),
        [](const DependencyHandle& value) { return value.kind == DisplayRecoveryKind::PersistentMode; });
    if (dependency == held.dependency_handles.end())
        return reservation_fail(error, "no persistent-mode transaction was explicitly selected for this reservation");

    const auto validate_binding = [&](DependencyHandle& selected, const std::wstring& path) {
        DisplayDriverRecoveryBinding current;
        if (!validate_dependency(selected.file, path, selected.kind,
                selected.transaction_id, held.lifecycle_file, held.compensation_file,
                held.lifecycle_state.operation_id, held.compensation_state.authorization.decision_id,
                *this, current, error)) return false;
        if (current.recovery != selected.binding.recovery ||
            current.compensation_sequence != selected.binding.compensation_sequence)
            return reservation_fail(error, "a selected CDB1 binding changed during its reserved observation");
        return true;
    };
    if (!validate_binding(*dependency, display_persistent_mode_store_path())) return false;

    std::vector<DisplayTopologyRecord> before;
    bool partial = false;
    if (!load_display_topology_records(dependency->file, before, &partial, error)) return false;
    if (partial || before.empty() || before.back().kind != DisplayTopologyRecordKind::PersistentMode)
        return reservation_fail(error, "selected persistent-mode journal does not end in a complete CPM1 record");

    DisplayDriverRecoveryPersistentModeObservation candidate{};
    if (!decode_persistent_display_mode_semantics(before.back().payload, candidate.semantics, error))
        return false;
    DisplayUninstallTopology uninstall;
    if (held.lifecycle_state.restore_baseline.topology.empty() ||
        !decode_display_uninstall_topology(held.lifecycle_state.restore_baseline.topology, uninstall, error))
        return reservation_fail(error, "selected persistent-mode observation requires the lifecycle's valid CUT2 baseline");
    candidate.output_mapping = map_persistent_mode_output_to_uninstall(candidate.semantics, uninstall);
    if (candidate.output_mapping.classification != DisplayRecoveryOutputMappingClass::UniqueBaselineMatch)
        return reservation_fail(error, "selected CPM1 monitor and adapter do not map uniquely to the original CUT2 output");

    std::vector<DisplayTopologyRecord> topology_before;
    DependencyHandle* topology_dependency = nullptr;
    const auto selected_topology = std::find_if(held.dependency_handles.begin(), held.dependency_handles.end(),
        [](const DependencyHandle& value) { return value.kind == DisplayRecoveryKind::Topology; });
    if (selected_topology != held.dependency_handles.end()) {
        topology_dependency = &*selected_topology;
        if (!validate_binding(*topology_dependency, display_topology_store_path())) return false;
        partial = false;
        if (!load_display_topology_records(topology_dependency->file, topology_before, &partial, error) ||
            partial || topology_before.empty())
            return reservation_fail(error, "selected topology journal is incomplete during cross-mapping");

        const auto recovery = std::find_if(topology_before.rbegin(), topology_before.rend(),
            [](const DisplayTopologyRecord& record) { return record.kind == DisplayTopologyRecordKind::Recovery; });
        if (recovery == topology_before.rend())
            return reservation_fail(error, "selected topology journal has no complete recovery snapshot for cross-mapping");
        const auto payload_class = classify_display_privacy_recovery_payload(recovery->payload);
        if (payload_class == DisplayPrivacyRecoveryPayloadClass::Invalid)
            return reservation_fail(error, "selected topology recovery snapshot has an unknown or malformed format");
        candidate.topology_binding = topology_dependency->binding;
        if (payload_class == DisplayPrivacyRecoveryPayloadClass::LegacyCvd5) {
            // CVD5 predates signed output-count changes. Preserve the baseline
            // CPM1 observation, but make the unavailable topology relation
            // explicit instead of guessing from output count or order.
            candidate.selected_topology = DisplayDriverRecoverySelectedTopologyClass::LegacyCvd5;
        } else {
            DisplayPrivacyRecoverySemantics topology;
            if (!decode_display_privacy_recovery_semantics(recovery->payload, topology, error))
                return reservation_fail(error, "selected topology recovery snapshot is not valid CVD6 evidence");
            auto matrix = assess_persistent_runtime_mode_candidates(candidate.semantics, uninstall, topology);
            if (!matrix.mapping_complete)
                return reservation_fail(error, "selected CPM1 and CVD6 outputs do not have a complete unique CUT2 cross-map");
            candidate.selected_topology = DisplayDriverRecoverySelectedTopologyClass::Cvd6;
            candidate.topology_mapping = matrix.topology_mapping;
            candidate.runtime_candidates = std::move(matrix);
        }
    }

    if (!observe_persistent_display_mode_planes(candidate.semantics, candidate.observed, error, std::move(backend)))
        return false;
    for (size_t plane = 0; plane < candidate.classification.size(); ++plane) {
        candidate.classification[plane] = assess_persistent_mode_plane_observation(
            candidate.semantics, static_cast<uint32_t>(plane), candidate.observed.planes[plane]);
        if (candidate.classification[plane] == PersistentModePlaneObservationClass::InvalidEvidence)
            return reservation_fail(error, "selected persistent-mode plane did not produce valid semantic evidence");
    }

    std::vector<DisplayTopologyRecord> after;
    partial = false;
    if (!load_display_topology_records(dependency->file, after, &partial, error)) return false;
    if (partial || !same_record_chain(before, after))
        return reservation_fail(error, "selected persistent-mode journal or binding changed during observation");
    if (!validate_binding(*dependency, display_persistent_mode_store_path())) return false;
    if (topology_dependency) {
        std::vector<DisplayTopologyRecord> topology_after;
        partial = false;
        if (!load_display_topology_records(topology_dependency->file, topology_after, &partial, error)) return false;
        if (partial || !same_record_chain(topology_before, topology_after))
            return reservation_fail(error, "selected topology journal changed during cross-mapping");
        if (!validate_binding(*topology_dependency, display_topology_store_path())) return false;
    }
    candidate.binding = dependency->binding;
    observation = std::move(candidate);
    if (error) error->clear();
    return true;
}

bool DisplayDriverRecoveryReservation::observe_selected_topology(
    DisplayDriverRecoveryTopologyObservation& observation, std::string* error,
    const DisplayDriverRecoveryObservationHooks& hooks) {
    observation = {};
    if (error) error->clear();
    if (!impl_ || !impl_->lease)
        return reservation_fail(error, "topology observation requires a live joint recovery reservation");
    auto& held = *impl_;
    auto dependency = std::find_if(held.dependency_handles.begin(), held.dependency_handles.end(),
        [](const DependencyHandle& value) { return value.kind == DisplayRecoveryKind::Topology; });
    if (dependency == held.dependency_handles.end())
        return reservation_fail(error, "no topology transaction was explicitly selected for this reservation");

    const auto validate_binding = [&](DependencyHandle& selected) {
        DisplayDriverRecoveryBinding current;
        if (!validate_dependency(selected.file, display_topology_store_path(), selected.kind,
                selected.transaction_id, held.lifecycle_file, held.compensation_file,
                held.lifecycle_state.operation_id, held.compensation_state.authorization.decision_id,
                *this, current, error)) return false;
        if (current.recovery != selected.binding.recovery ||
            current.compensation_sequence != selected.binding.compensation_sequence)
            return reservation_fail(error, "selected topology CDB1 binding changed during its reserved observation");
        return true;
    };
    if (!validate_binding(*dependency)) return false;

    std::vector<DisplayTopologyRecord> before;
    bool partial = false;
    if (!load_display_topology_records(dependency->file, before, &partial, error) ||
        partial || before.empty() || before.back().kind == DisplayTopologyRecordKind::Terminal)
        return reservation_fail(error, "selected topology journal is incomplete or no longer active");
    const auto recovery = std::find_if(before.rbegin(), before.rend(), [](const DisplayTopologyRecord& record) {
        return record.kind == DisplayTopologyRecordKind::Recovery;
    });
    if (recovery == before.rend())
        return reservation_fail(error, "selected topology journal has no recovery snapshot to observe");

    DisplayDriverRecoveryTopologyObservation candidate{};
    candidate.binding = dependency->binding;
    candidate.baseline_layout = held.lifecycle_state.restore_baseline.topology;
    DisplayUninstallTopology baseline;
    if (candidate.baseline_layout.empty() ||
        !decode_display_uninstall_topology(candidate.baseline_layout, baseline, error) ||
        !baseline.desktop.has_boot_id)
        return reservation_fail(error, "selected topology observation requires a complete boot-bound CUT baseline");

    candidate.payload_class = classify_display_privacy_recovery_payload(recovery->payload);
    if (candidate.payload_class == DisplayPrivacyRecoveryPayloadClass::Invalid)
        return reservation_fail(error, "selected topology recovery snapshot has an unknown or malformed format");
    if (candidate.payload_class == DisplayPrivacyRecoveryPayloadClass::Cvd6) {
        if (!decode_display_privacy_recovery_semantics(recovery->payload, candidate.semantics, error))
            return reservation_fail(error, "selected topology recovery snapshot is not valid CVD6 evidence");
        candidate.mapping = map_display_privacy_topology_to_uninstall(baseline, candidate.semantics);
        if (candidate.mapping.classification != DisplayRecoveryTopologyMappingClass::Complete)
            return reservation_fail(error, "selected CVD6 outputs do not have a complete unique CUT2 identity map");
    }

    const auto capture = hooks.current_topology ? hooks.current_topology :
        DisplayUninstallTopologyReader([](std::vector<uint8_t>& bytes, std::string* capture_error) {
            return capture_display_uninstall_topology(bytes, capture_error);
        });
    const auto ready = hooks.desktop_ready ? hooks.desktop_ready :
        std::function<bool(const DisplayUninstallDesktopContext&, std::string*)>(display_uninstall_desktop_ready);
    std::vector<uint8_t> first, second;
    for (auto* sample : {&first, &second}) {
        if (!capture(*sample, error)) return false;
        DisplayUninstallTopology current;
        if (!decode_display_uninstall_topology(*sample, current, error) || !current.desktop.has_boot_id ||
            current.desktop != baseline.desktop)
            return reservation_fail(error, "current topology is not bound to the uninstall login and boot context");
        if (!ready(current.desktop, error)) return false;
    }
    if (first != second)
        return reservation_fail(error, "current CCD topology changed during its reserved double-sample observation");
    candidate.current_layout = std::move(second);

    std::vector<DisplayTopologyRecord> after;
    partial = false;
    if (!load_display_topology_records(dependency->file, after, &partial, error) ||
        partial || !same_record_chain(before, after) || !validate_binding(*dependency))
        return reservation_fail(error, "selected topology journal or binding changed during observation");
    observation = std::move(candidate);
    if (error) error->clear();
    return true;
}

bool DisplayDriverRecoveryReservation::validate_unchanged(std::string* error) {
    if (error) error->clear();
    if (!impl_ || !impl_->lease)
        return reservation_fail(error, "source validation requires a live joint recovery reservation");
    auto& held = *impl_;
    DisplayDriverLifecycleState lifecycle_now;
    DisplayDriverCompensationState compensation_now;
    if (!load_display_driver_lifecycle_store(held.lifecycle_file, lifecycle_now, error) ||
        !load_display_driver_compensation_store(held.compensation_file, held.lifecycle_file, compensation_now, error) ||
        lifecycle_now.operation_id != held.lifecycle_state.operation_id ||
        lifecycle_now.phase != held.lifecycle_state.phase ||
        lifecycle_now.has_restore_baseline != held.lifecycle_state.has_restore_baseline ||
        lifecycle_now.restore_baseline.topology != held.lifecycle_state.restore_baseline.topology ||
        compensation_now.operation_id != held.compensation_state.operation_id ||
        compensation_now.sequence != held.compensation_state.sequence ||
        compensation_now.authorization.decision_id != held.compensation_state.authorization.decision_id)
        return reservation_fail(error, "source lifecycle or compensation decision changed before plan publication");
    for (auto& dependency : held.dependency_handles) {
        const auto& path = dependency.kind == DisplayRecoveryKind::Topology
            ? display_topology_store_path() : display_persistent_mode_store_path();
        DisplayDriverRecoveryBinding current;
        if (!validate_dependency(dependency.file, path, dependency.kind, dependency.transaction_id,
                held.lifecycle_file, held.compensation_file, held.lifecycle_state.operation_id,
                held.compensation_state.authorization.decision_id, *this, current, error) ||
            current.recovery != dependency.binding.recovery ||
            current.compensation_sequence != dependency.binding.compensation_sequence)
            return reservation_fail(error, "a selected CDB1 source binding changed before plan publication");
    }
    return true;
}
} // namespace chast
