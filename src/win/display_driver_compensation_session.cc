#include "win/display_driver_compensation_session.h"
#include "win/display_driver_compensation_execute.h"
#include "win/display_topology_store.h"
#include "win/persistent_display_mode.h"
#include "chast/display_privacy.h"
#include "chast/machine_state_security.h"
#include <utility>
#include <algorithm>
#include <cfgmgr32.h>

namespace chast {
namespace compensation_session_detail {
bool session_fail(std::string* error, const char* detail) {
    if (error) *error = detail;
    return false;
}
bool desktop_idle(std::string* error) {
    std::string detail;
    if (display_recovery_store_pending(&detail) || !detail.empty())
        return session_fail(error, "another topology or persistent-mode recovery is pending or unreadable");
    return true;
}
bool context_matches(const DisplayDriverLifecycleState& original, std::string* error) {
    DisplayUninstallTopology desktop;
    DisplayUninstallDesktopContext current;
    if (!decode_display_uninstall_topology(original.restore_baseline.topology, desktop, error) ||
        !read_display_uninstall_context(current, error)) return false;
    if (!desktop.desktop.has_boot_id || !current.has_boot_id || current != desktop.desktop)
        return session_fail(error, "original boot and login must match before preparing compensation");
    return display_uninstall_desktop_ready(current, error);
}
bool eligible(const DisplayDriverCompensationAssessment& assessment) {
    using Class = DisplayDriverCompensationClass;
    return assessment.classification == Class::AdapterRestoreRequired ||
        assessment.classification == Class::OutputRestoreRequired ||
        assessment.classification == Class::LayoutVerificationRequired;
}
bool preserves_progress(const DisplayDriverLifecycleState& original, const DisplayDriverCompensationState& record,
    const DisplayDriverCompensationObservation& current, const DisplayDriverCompensationAssessment& assessment,
    std::string* error) {
    using Phase = DisplayDriverCompensationPhase;
    if (record.observation.runtime.size() != current.runtime.size())
        return session_fail(error, "current compensation runtime no longer matches the recorded adapter set");
    for (size_t i = 0; i < current.runtime.size(); ++i) {
        const bool before = (record.observation.runtime[i].status & DN_STARTED) != 0;
        const bool now = (current.runtime[i].status & DN_STARTED) != 0;
        // An unknown submitted action may have taken effect before the old
        // owner died. Observe it, but do not infer drain evidence or replay it.
        const bool unknown_target = (record.phase == Phase::AdapterIntent || record.phase == Phase::AdapterDrained) &&
            record.adapter_index == i;
        if ((before && !now) || (!before && now && !unknown_target))
            return session_fail(error, "recorded adapter progress regressed or changed outside its unresolved action");
    }
    const auto prior_desktop = assess_display_uninstall_desktop(original.restore_baseline.topology,
        record.observation.topology, original.baseline.monitor_instances);
    const auto& prior_ids = record.observation.inventory.monitor_instances;
    const auto& current_ids = current.inventory.monitor_instances;
    const auto& prior_missing = prior_desktop.missing_original_virtual_outputs;
    const auto& current_missing = assessment.desktop.missing_original_virtual_outputs;
    if (!std::includes(current_ids.begin(), current_ids.end(), prior_ids.begin(), prior_ids.end()) ||
        !std::includes(prior_missing.begin(), prior_missing.end(), current_missing.begin(), current_missing.end()))
        return session_fail(error, "previously observed original outputs disappeared after compensation");
    return true;
}
} // namespace compensation_session_detail

struct DisplayDriverCompensationSession::Impl {
    HANDLE lifecycle = INVALID_HANDLE_VALUE, compensation = INVALID_HANDLE_VALUE;
    DWORD owner_thread = GetCurrentThreadId();
    bool handed_off = false;
    DisplayDriverLifecycleState original;
    std::unique_ptr<DisplayChangeLease> lease;
    VirtualDisplayPackageGuard package;
    std::string digest;
    ~Impl() {
        if (compensation != INVALID_HANDLE_VALUE) CloseHandle(compensation);
        if (lifecycle != INVALID_HANDLE_VALUE) CloseHandle(lifecycle);
    }
    bool usable(std::string* error) const {
        using namespace compensation_session_detail;
        return (!handed_off && GetCurrentThreadId() == owner_thread && lifecycle != INVALID_HANDLE_VALUE &&
            lease && package.active() && !package.native_handles().empty()) ||
            session_fail(error, "compensation preparation must retain its owner thread, journals, display lease and package locks");
    }
};
DisplayDriverCompensationSession::DisplayDriverCompensationSession() : impl_(std::make_unique<Impl>()) {}
DisplayDriverCompensationSession::~DisplayDriverCompensationSession() = default;

std::unique_ptr<DisplayDriverCompensationSession> DisplayDriverCompensationSession::prepare(
    const std::string& operation_id, std::string* error, DisplayCompensationDesktopRetirement* retired) {
    using namespace compensation_session_detail;
    if (retired) *retired = {};
    if (error) error->clear();
    if (operation_id.empty() || !process_is_elevated_administrator()) {
        session_fail(error, "compensation preparation requires an administrator and explicit operation ID"); return {};
    }
    if (!display_driver_finalization_disk_idle(error)) return {};
    auto session = std::unique_ptr<DisplayDriverCompensationSession>(new DisplayDriverCompensationSession);
    auto& held = *session->impl_;
    held.lifecycle = open_display_driver_lifecycle_store(display_driver_lifecycle_pending_path(), operation_id, error);
    if (held.lifecycle == INVALID_HANDLE_VALUE ||
        !load_display_driver_lifecycle_store(held.lifecycle, held.original, error)) return {};
    if (!held.original.has_restore_baseline ||
        (held.original.phase != DisplayDriverLifecyclePhase::StopConfirmed &&
         held.original.phase != DisplayDriverLifecyclePhase::RemoveIntent)) {
        session_fail(error, "compensation preparation requires a confirmed stop with complete original evidence"); return {};
    }
    if (!display_driver_command_disk_idle(error) || !context_matches(held.original, error)) return {};
    if (retired) {
        // The exact original lifecycle is held and the current login verified.
        // These functions can only finish an existing per-user terminal record;
        // an unresolved desktop transaction never receives a device capability.
        const auto finish = [&](bool mode, bool& archived) {
            const auto path = mode ? display_persistent_mode_store_path() : display_topology_store_path();
            std::string detail;
            const bool pending = display_recovery_store_pending_at(path, &detail);
            if (!pending) {
                if (!detail.empty()) return session_fail(error, detail.c_str());
                return true;
            }
            const bool done = mode ? finish_completed_persistent_display_mode_recovery(error) != PersistentModeRecoveryResult::Failed
                : finish_completed_display_topology_recovery(error) != DisplayTopologyRestore::Failed;
            if (!done) return false;
            detail.clear();
            if (display_recovery_store_pending_at(path, &detail) || !detail.empty())
                return session_fail(error, "a desktop recovery record remains or changed during metadata coordination");
            archived = true;
            return true;
        };
        if (!finish(true, retired->persistent_mode) || !finish(false, retired->topology) ||
            !context_matches(held.original, error)) return {};
    }
    if (!desktop_idle(error)) return {};
    const auto pending = display_driver_compensation_pending_path();
    if (GetFileAttributesW(pending.c_str()) != INVALID_FILE_ATTRIBUTES) {
        held.compensation = open_display_driver_compensation_store(held.lifecycle, operation_id, error);
        if (held.compensation == INVALID_HANDLE_VALUE) return {};
    } else {
        const auto code = GetLastError();
        if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND) {
            session_fail(error, "cannot inspect existing compensation evidence"); return {};
        }
    }
    held.lease = DisplayChangeLease::topology_for_driver_compensation(error);
    if (!held.lease) return {};
    if (verify_virtual_display_package(default_virtual_display_package_dir(), error, nullptr, &held.digest, &held.package) !=
            VirtualDisplayPackageStatus::Ok || !held.package.active() || held.package.native_handles().empty()) {
        session_fail(error, "compensation package verification did not retain protected file locks"); return {};
    }
    if (held.digest != held.original.restore_baseline.package_sha256) {
        session_fail(error, "verified package differs from the original uninstall package"); return {};
    }
    DisplayDriverCompensationObservation observed;
    DisplayDriverCompensationAssessment assessment;
    if (!session->observe(observed, assessment, error)) return {};
    return session;
}

bool collect_display_driver_compensation_observation(const DisplayDriverLifecycleState& original,
    const DisplayDriverCompensationState* progress, const std::string& verified_digest,
    DisplayDriverCompensationObservation& out, DisplayDriverCompensationAssessment& assessment, std::string* error) {
    using namespace compensation_session_detail;
    out = {}; assessment = {};
    if (error) error->clear();
    if (!process_is_elevated_administrator()) return session_fail(error, "compensation observations require the elevated preparation owner");
    if (!display_driver_finalization_disk_idle(error) || !display_driver_command_disk_idle(error) || !context_matches(original, error) || !desktop_idle(error)) return false;
    DisplayDriverCompensationObservation first, second;
    first.verified_package_sha256 = second.verified_package_sha256 = verified_digest;
    first.inventory = probe_virtual_display();
    if (!same_virtual_display_inventory(first.inventory, first.inventory) ||
        first.inventory.adapter_instances != original.baseline.adapter_instances ||
        first.inventory.service_registered != original.baseline.service_registered)
        return session_fail(error, "compensation cannot treat partial or changed devices as the intact original adapters");
    if (!capture_display_uninstall_topology(first.topology, error) ||
        !read_virtual_display_adapter_runtime(first.inventory.adapter_instances, first.runtime, error) ||
        !read_install_record(&first.ownership) ||
        !read_virtual_display_adapter_runtime(first.inventory.adapter_instances, second.runtime, error) ||
        !read_install_record(&second.ownership) || !capture_display_uninstall_topology(second.topology, error))
        return session_fail(error, "cannot collect complete current desktop, adapter and ownership evidence under compensation locks");
    second.inventory = probe_virtual_display();
    if (!display_driver_finalization_disk_idle(error) || !display_driver_command_disk_idle(error) || !context_matches(original, error) || !desktop_idle(error)) return false;
    if (!same_virtual_display_inventory(first.inventory, second.inventory) || first.runtime != second.runtime ||
        !same_display_uninstall_topology(first.topology, second.topology) ||
        virtual_display_install_json(first.ownership) != virtual_display_install_json(second.ownership))
        return session_fail(error, "current compensation evidence changed while holding the preparation resources");
    auto checked = assess_display_driver_compensation(original, false, second.inventory, second.runtime,
        second.verified_package_sha256, second.ownership, second.topology);
    if (!eligible(checked)) {
        if (error) *error = checked.detail;
        return false;
    }
    if (progress && !preserves_progress(original, *progress, second, checked, error)) return false;
    out = std::move(second); assessment = std::move(checked);
    return true;
}
bool DisplayDriverCompensationSession::observe(DisplayDriverCompensationObservation& out,
    DisplayDriverCompensationAssessment& assessment, std::string* error) {
    out = {}; assessment = {};
    if (error) error->clear();
    auto& held = *impl_;
    if (!held.usable(error)) return false;
    DisplayDriverCompensationState record;
    const bool existing = held.compensation != INVALID_HANDLE_VALUE;
    if (existing && !load_display_driver_compensation_store(held.compensation, held.lifecycle, record, error)) return false;
    return collect_display_driver_compensation_observation(held.original, existing ? &record : nullptr,
        held.digest, out, assessment, error);
}
bool DisplayDriverCompensationSession::authorize(std::string* error) {
    using namespace compensation_session_detail;
    auto& held = *impl_;
    if (!held.usable(error)) return false;
    if (held.compensation != INVALID_HANDLE_VALUE)
        return session_fail(error, "compensation already has an administrator decision; do not replace it");
    DisplayDriverCompensationObservation observed;
    DisplayDriverCompensationAssessment assessment;
    if (!observe(observed, assessment, error)) return false;
    held.compensation = authorize_display_driver_compensation_store(held.lifecycle, held.original.operation_id, observed, error);
    return held.compensation != INVALID_HANDLE_VALUE;
}
bool DisplayDriverCompensationSession::load_record(DisplayDriverCompensationState& record, std::string* error) {
    record = {};
    if (!impl_->usable(error)) return false;
    if (impl_->compensation == INVALID_HANDLE_VALUE)
        return compensation_session_detail::session_fail(error, "compensation has not received an administrator decision");
    return load_display_driver_compensation_store(impl_->compensation, impl_->lifecycle, record, error);
}
std::unique_ptr<DisplayDriverCompensationGuard> DisplayDriverCompensationSession::handoff(std::string* error) {
    DisplayDriverCompensationState record;
    DisplayDriverCompensationObservation observed;
    DisplayDriverCompensationAssessment assessment;
    if (!load_record(record, error) || !observe(observed, assessment, error)) return {};
    // Freeze before spawning: on a failed/timed-out startup the child might
    // still be checking inherited shared file positions. Do not reuse them.
    impl_->handed_off = true;
    return DisplayDriverCompensationGuard::start(impl_->lifecycle, impl_->compensation, impl_->lease->handles()[0],
        impl_->package.native_handles(), record, error);
}
std::unique_ptr<DisplayDriverCompensationGuard> DisplayDriverCompensationSession::restore_next_adapter(std::string* error) {
    DisplayDriverCompensationState record;
    DisplayDriverCompensationObservation observed;
    DisplayDriverCompensationAssessment assessment;
    if (!load_record(record, error) || !observe(observed, assessment, error)) return {};
    uint32_t index = UINT32_MAX;
    if (!next_display_driver_compensation_adapter(record, index, error)) return {};
    impl_->handed_off = true;
    return DisplayDriverCompensationGuard::start(impl_->lifecycle, impl_->compensation, impl_->lease->handles()[0],
        impl_->package.native_handles(), record, error, {}, index);
}
bool DisplayDriverCompensationSession::confirm_drained_adapter(std::string* error) {
    DisplayDriverCompensationState record;
    if (!load_record(record, error)) return false;
    if ((record.journal_version != 2 && record.journal_version != 3) || record.phase != DisplayDriverCompensationPhase::AdapterDrained)
        return compensation_session_detail::session_fail(error, "effect-only recovery requires a CDC2/CDC3 drained adapter; legacy or unknown actions cannot be promoted");
    if (!display_adapter_execution_allows_confirmation(record.execution, error)) return false;
    const auto read = [&](DisplayDriverCompensationObservation& observed, std::string* detail) {
        DisplayDriverCompensationAssessment assessment;
        return observe(observed, assessment, detail);
    };
    DisplayDriverCompensationObservation accepted;
    return observe_display_driver_adapter_restored(impl_->original, record, read, accepted, error) &&
        append_display_driver_compensation_store(impl_->compensation, impl_->lifecycle,
            DisplayDriverCompensationPhase::AdapterConfirmed, record.adapter_index, accepted, error);
}
std::unique_ptr<DisplayDriverCompensationGuard> DisplayDriverCompensationSession::restore_next_desktop(std::string* error) {
    DisplayDriverCompensationState record;
    DisplayDriverCompensationObservation observed;
    DisplayDriverCompensationAssessment assessment;
    auto intent = DisplayDriverCompensationPhase::Authorized;
    if (!load_record(record, error) || !next_display_driver_compensation_desktop(record, intent, error) ||
        !observe(observed, assessment, error)) return {};
    impl_->handed_off = true;
    return DisplayDriverCompensationGuard::start(impl_->lifecycle, impl_->compensation, impl_->lease->handles()[0],
        impl_->package.native_handles(), record, error, {}, UINT32_MAX, intent);
}
bool DisplayDriverCompensationSession::confirm_drained_desktop(std::string* error) {
    using Phase = DisplayDriverCompensationPhase;
    DisplayDriverCompensationState record;
    if (!load_record(record, error)) return false;
    const bool layout = record.phase == Phase::LayoutDrained;
    if (record.journal_version != 3 || (!layout && record.phase != Phase::OutputsDrained))
        return compensation_session_detail::session_fail(error, "effect-only desktop recovery requires a CDC3 drained output/layout request");
    if (!display_desktop_execution_allows_confirmation(record.desktop_execution, layout, error)) return false;
    const auto read = [&](DisplayDriverCompensationObservation& observed, std::string* detail) {
        DisplayDriverCompensationAssessment assessment;
        return observe(observed, assessment, detail);
    };
    DisplayDriverCompensationObservation accepted;
    const bool confirmed = layout ? observe_display_driver_layout_restored(impl_->original, record, read, accepted, error) :
        observe_display_driver_outputs_restored(impl_->original, record, read, accepted, error);
    return confirmed && append_display_driver_compensation_store(impl_->compensation, impl_->lifecycle,
        layout ? Phase::LayoutConfirmed : Phase::OutputsConfirmed, UINT32_MAX, accepted, error);
}
bool DisplayDriverCompensationSession::finalize_rollback(DisplayDriverCompensationFinalization& result, std::string* error) {
    result = {};
    using Phase = DisplayDriverCompensationPhase;
    DisplayDriverCompensationState record;
    if (!load_record(record, error) || record.journal_version != 3 ||
        (record.phase != Phase::LayoutConfirmed && record.phase != Phase::RollbackVerified))
        return compensation_session_detail::session_fail(error, "joint rollback finalization requires a CDC3 confirmed layout");
    const auto read = [&](DisplayDriverCompensationObservation& observed, std::string* detail) {
        DisplayDriverCompensationAssessment assessment;
        return observe(observed, assessment, detail);
    };
    DisplayDriverCompensationObservation accepted;
    if (!observe_display_driver_rollback_restored(impl_->original, record, read, accepted, error)) return false;
    if (record.phase == Phase::LayoutConfirmed && !append_display_driver_compensation_store(impl_->compensation, impl_->lifecycle,
        Phase::RollbackVerified, UINT32_MAX, accepted, error)) return false;
    impl_->handed_off = true;
    return finalize_display_driver_compensation_store(impl_->compensation, impl_->lifecycle, result, error);
}
} // namespace chast
