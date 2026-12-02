#define NOMINMAX
#include "win/display_recovery_coordinator_verify.h"
#include "win/display_driver_pending.h"
#include "win/display_uninstall_topology.h"
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <cwchar>
#include <limits>

namespace chast {
namespace {
bool fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}

bool same_luid(LUID left, LUID right) {
    return left.LowPart == right.LowPart && left.HighPart == right.HighPart;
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

bool digest(const std::vector<uint8_t>& bytes, std::array<uint8_t, 32>& output) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD object_bytes = 0, received = 0;
    std::vector<uint8_t> object;
    bool ok = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
        BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&object_bytes),
            sizeof(object_bytes), &received, 0) >= 0 && received == sizeof(object_bytes) && object_bytes;
    if (ok) {
        object.resize(object_bytes);
        ok = BCryptCreateHash(algorithm, &hash, object.data(), object_bytes, nullptr, 0, 0) >= 0 &&
            bytes.size() <= std::numeric_limits<ULONG>::max() &&
            (bytes.empty() || BCryptHashData(hash, const_cast<PUCHAR>(bytes.data()),
                static_cast<ULONG>(bytes.size()), 0) >= 0) &&
            BCryptFinishHash(hash, output.data(), static_cast<ULONG>(output.size()), 0) >= 0;
    }
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    return ok;
}

void append_u32(std::vector<uint8_t>& bytes, uint32_t value) {
    for (unsigned i = 0; i != 4; ++i) bytes.push_back(static_cast<uint8_t>(value >> (i * 8)));
}

std::vector<uint8_t> evidence_payload(DisplayRecoveryCoordinatorActionKind kind,
    const std::vector<uint8_t>& observed) {
    std::vector<uint8_t> material{'C', 'R', 'V', '1'};
    append_u32(material, static_cast<uint32_t>(kind));
    std::array<uint8_t, 32> hash{};
    if (!digest(observed, hash)) return {};
    material.insert(material.end(), hash.begin(), hash.end());
    return material;
}

bool encode_mode_value(const PersistentModeSemanticValue& value, std::vector<uint8_t>& bytes) {
    bytes.clear();
    bytes.reserve(44);
    append_u32(bytes, value.fields);
    append_u32(bytes, value.width);
    append_u32(bytes, value.height);
    append_u32(bytes, value.refresh_hz);
    append_u32(bytes, value.bits_per_pixel);
    append_u32(bytes, static_cast<uint32_t>(value.position_x));
    append_u32(bytes, static_cast<uint32_t>(value.position_y));
    append_u32(bytes, value.orientation);
    append_u32(bytes, value.display_flags);
    append_u32(bytes, value.fixed_output);
    return true;
}

bool observe_layout(const DisplayRecoveryCoordinatorPlan& plan,
    const DisplayDriverRecoveryObservationHooks& hooks,
    std::vector<uint8_t>& evidence, std::string* error) {
    evidence.clear();
    const auto capture = hooks.current_topology ? hooks.current_topology :
        DisplayUninstallTopologyReader([](std::vector<uint8_t>& bytes, std::string* detail) {
            return capture_display_uninstall_topology(bytes, detail);
        });
    const auto ready = hooks.desktop_ready ? hooks.desktop_ready :
        std::function<bool(const DisplayUninstallDesktopContext&, std::string*)>(display_uninstall_desktop_ready);
    std::vector<uint8_t> candidate;
    if (!capture(candidate, error))
        return error && !error->empty() ? false : fail(error, "cannot capture the current desktop layout for read-only verification");
    DisplayUninstallTopology expected, observed;
    if (!decode_display_uninstall_topology(plan.target_layout, expected, error) ||
        !decode_display_uninstall_topology(candidate, observed, error) ||
        observed.desktop != expected.desktop || !ready(observed.desktop, error))
        return fail(error, "layout verification is not bound to the approved login, boot and ready desktop");
    if (candidate != plan.target_layout)
        return fail(error, "current CCD layout does not exactly match the approved full-layout target");
    evidence = evidence_payload(DisplayRecoveryCoordinatorActionKind::VerifyLayout, candidate);
    return !evidence.empty() || fail(error, "cannot hash the observed CCD layout");
}

bool observe_mode(DisplayDriverRecoveryReservation& reservation,
    const DisplayRecoveryCoordinatorPlan& plan, const DisplayRecoveryCoordinatorAction& action,
    std::shared_ptr<PersistentDisplayModeBackend> backend,
    std::vector<uint8_t>& evidence, std::string* error) {
    evidence.clear();
    if (action.source_index >= plan.sources.size() || action.mode_target_index >= plan.mode_targets.size())
        return fail(error, "mode verification action has no exact approved source and target");
    const auto& source = plan.sources[action.source_index];
    const auto& target = plan.mode_targets[action.mode_target_index];
    if (source.binding.recovery.identity.kind != DisplayRecoveryKind::PersistentMode ||
        target.output_index != source.output_index ||
        target.plane != (action.kind == DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode ? 0u : 1u))
        return fail(error, "mode verification action does not match its CCO1 source or plane");
    DisplayDriverRecoveryPersistentModeObservation observed;
    if (!reservation.observe_selected_persistent_mode(observed, error, std::move(backend)) ||
        !same_binding(observed.binding, source.binding) ||
        observed.output_mapping.classification != DisplayRecoveryOutputMappingClass::UniqueBaselineMatch ||
        observed.output_mapping.monitor_instance.empty() ||
        _wcsicmp(observed.output_mapping.monitor_instance.c_str(), source.monitor_instance.c_str()) != 0 ||
        !same_luid(observed.output_mapping.target_adapter, source.target_adapter) ||
        observed.output_mapping.target_id != source.target_id ||
        _wcsicmp(observed.semantics.monitor.c_str(), source.monitor_interface.c_str()) != 0)
        return fail(error, "mode verification could not revalidate the exact reserved CPM1 identity");
    const auto& value = observed.observed.planes[target.plane];
    if (value != target.value)
        return fail(error, target.plane == 0
            ? "runtime display mode does not match the approved target"
            : "saved registry display mode does not match the approved target");
    std::vector<uint8_t> encoded;
    encode_mode_value(value, encoded);
    evidence = evidence_payload(action.kind, encoded);
    return !evidence.empty() || fail(error, "cannot hash the observed display mode plane");
}

bool observe_action(DisplayDriverRecoveryReservation& reservation,
    const DisplayRecoveryCoordinatorPlan& plan, const DisplayRecoveryCoordinatorAction& action,
    std::shared_ptr<PersistentDisplayModeBackend> mode_backend,
    const DisplayDriverRecoveryObservationHooks& hooks,
    std::vector<uint8_t>& evidence, std::string* error) {
    if (!reservation.validate_unchanged(error)) return false;
    switch (action.kind) {
    case DisplayRecoveryCoordinatorActionKind::VerifyLayout:
        return observe_layout(plan, hooks, evidence, error);
    case DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode:
    case DisplayRecoveryCoordinatorActionKind::VerifySavedMode:
        return observe_mode(reservation, plan, action, std::move(mode_backend), evidence, error);
    default:
        return fail(error, "approved CCO1 contains a write or unsupported action; read-only verifier refused it");
    }
}

bool append_progress(DisplayDriverRecoveryReservation& reservation, HANDLE store,
    DisplayRecoveryCoordinatorJournal& journal, DisplayRecoveryCoordinatorRecordKind kind,
    uint32_t action_id, const std::vector<uint8_t>& payload, std::string* error) {
    if (!reservation.validate_unchanged(error) ||
        !append_display_recovery_coordinator_store(reservation, store, kind, action_id, payload, error)) return false;
    return load_display_recovery_coordinator_store(reservation, store, journal, error);
}

bool readonly_action(DisplayRecoveryCoordinatorActionKind kind) {
    return kind == DisplayRecoveryCoordinatorActionKind::VerifyLayout ||
        kind == DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode ||
        kind == DisplayRecoveryCoordinatorActionKind::VerifySavedMode;
}
} // namespace

bool verify_display_recovery_coordinator_plan_readonly(
    DisplayDriverRecoveryReservation& reservation, HANDLE store,
    DisplayRecoveryCoordinatorVerificationResult& result, std::string* error,
    std::shared_ptr<PersistentDisplayModeBackend> mode_backend,
    const DisplayDriverRecoveryObservationHooks& hooks) {
    result = {};
    if (error) error->clear();
    if (!reservation.active() || !store || store == INVALID_HANDLE_VALUE)
        return fail(error, "read-only verification requires a live source reservation and writable pending-plan handle");
    DisplayRecoveryCoordinatorJournal journal;
    if (!load_display_recovery_coordinator_store(reservation, store, journal, error)) return false;
    DisplayRecoveryCoordinatorPlan plan;
    if (!decode_display_recovery_coordinator_plan(journal.canonical_plan_bytes, plan, error)) return false;
    if (plan.actions.empty() || !std::all_of(plan.actions.begin(), plan.actions.end(), [](const auto& action) {
            return readonly_action(action.kind);
        }))
        return fail(error, "read-only verification accepts plans containing only VerifyLayout and mode verification actions");
    DisplayRecoveryCoordinatorApproval approval;
    if (!validate_display_recovery_coordinator_approval(reservation, store, approval, error)) return false;

    result.total_actions = static_cast<uint32_t>(plan.actions.size());
    for (;;) {
        const size_t completed_actions = journal.records.size() / 3;
        result.verified_actions = static_cast<uint32_t>(completed_actions);
        if (completed_actions == plan.actions.size()) {
            result.complete = true;
            result.sources_remain_pending = true;
            if (error) error->clear();
            return true;
        }
        const auto& action = plan.actions[completed_actions];
        const uint32_t stage = static_cast<uint32_t>(journal.records.size() % 3);
        if (stage == 0) {
            if (!append_progress(reservation, store, journal,
                    DisplayRecoveryCoordinatorRecordKind::ActionIntent, action.id, {0x01}, error)) return false;
        }

        if (journal.records.size() % 3 == 1) {
            std::vector<uint8_t> first, second;
            if (!observe_action(reservation, plan, action, mode_backend, hooks, first, error) ||
                !observe_action(reservation, plan, action, mode_backend, hooks, second, error)) return false;
            if (first != second)
                return fail(error, "independent read-only samples differ; the action remains pending for a later stable observation");
            if (!append_progress(reservation, store, journal,
                    DisplayRecoveryCoordinatorRecordKind::ObservationReceipt, action.id, first, error)) return false;
        }

        if (journal.records.size() % 3 == 2) {
            if (journal.records.empty() || journal.records.back().kind != DisplayRecoveryCoordinatorRecordKind::ObservationReceipt)
                return fail(error, "pending read-only action has no durable first-round observation receipt");
            const auto receipt = journal.records.back().payload;
            std::vector<uint8_t> first, second;
            if (!observe_action(reservation, plan, action, mode_backend, hooks, first, error) ||
                !observe_action(reservation, plan, action, mode_backend, hooks, second, error)) return false;
            if (first != second || first != receipt)
                return fail(error, "independent confirmation differs from the durable observation receipt; preserve the pending plan");
            if (!append_progress(reservation, store, journal,
                    DisplayRecoveryCoordinatorRecordKind::EffectConfirmed, action.id, second, error)) return false;
        }
    }
}

bool verify_pending_display_recovery_coordinator_plan_readonly(
    DisplayRecoveryCoordinatorVerificationResult& result, std::string* error) {
    result = {};
    if (error) error->clear();
    DisplayRecoveryCoordinatorPlan bootstrap;
    std::vector<uint8_t> bootstrap_bytes;
    if (!read_display_recovery_coordinator_plan_bootstrap(bootstrap, bootstrap_bytes, error)) return false;
    DisplayDriverRecoverySelection selection;
    for (const auto& source : bootstrap.sources) {
        auto& selected = source.binding.recovery.identity.kind == DisplayRecoveryKind::Topology
            ? selection.topology_transaction_id : selection.persistent_mode_transaction_id;
        if (!selected.empty()) return fail(error, "CCO1 selects more than one fixed journal for one recovery kind");
        selected = source.binding.recovery.identity.transaction_id;
    }
    auto reservation = DisplayDriverRecoveryReservation::prepare(bootstrap.operation_id, selection, error);
    if (!reservation || !reservation->active()) return false;
    HANDLE store = open_display_recovery_coordinator_store(*reservation, error);
    if (store == INVALID_HANDLE_VALUE) return false;
    DisplayRecoveryCoordinatorJournal journal;
    const bool loaded = load_display_recovery_coordinator_store(*reservation, store, journal, error);
    if (!loaded || journal.canonical_plan_bytes != bootstrap_bytes) {
        CloseHandle(store);
        return fail(error, "pending CCO1 changed during reservation acquisition; review and verify it again");
    }
    const bool verified = verify_display_recovery_coordinator_plan_readonly(*reservation, store, result, error);
    CloseHandle(store);
    return verified;
}

} // namespace chast
