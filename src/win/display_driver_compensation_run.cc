#include "win/display_driver_compensation_run.h"
#include "win/display_driver_compensation_session.h"
#include "win/display_driver_compensation_execute.h"
#include "chast/machine_state_security.h"
#include <algorithm>

namespace chast {
bool run_display_driver_compensation_rollback(const std::string& operation_id,
    bool approved, DWORD timeout_ms, DisplayDriverCompensationRunResult& result, std::string* error) {
    result = {};
    if (error) error->clear();
    const auto refuse = [&](const char* detail) { if (error) *error = detail; return false; };
    if (!approved || operation_id.size() != 32 || !std::all_of(operation_id.begin(), operation_id.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }) || !timeout_ms || timeout_ms > 300000)
        return refuse("rollback requires explicit approval, an exact operation ID and a bounded wait");
    const auto deadline = GetTickCount64() + timeout_ms;
    uint64_t previous_sequence = 0;
    unsigned output_probe_retries = 0;
    unsigned never_started_retries = 0;
    std::string decision;
    using Phase = DisplayDriverCompensationPhase;
    for (uint64_t step = 0; step != kMaxDisplayDriverCompensationFrames; ++step) {
        const auto remaining = [&]() -> DWORD {
            const auto now = GetTickCount64();
            return now < deadline ? static_cast<DWORD>(deadline - now) : 0;
        };
        if (!remaining()) {
            result.pending = true;
            return refuse("rollback wait expired; retain pending evidence and inspect the original operation before continuing");
        }
        DisplayCompensationDesktopRetirement retired;
        auto session = DisplayDriverCompensationSession::prepare(operation_id, error, &retired);
        result.persistent_mode_archived |= retired.persistent_mode;
        result.topology_archived |= retired.topology;
        if (!session) return false;
        // The exclusive original lifecycle prevents another preparation from
        // creating/replacing a decision while this absence check is used.
        const auto attributes = GetFileAttributesW(display_driver_compensation_pending_path().c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const auto code = GetLastError();
            if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND)
                return refuse("cannot inspect the original compensation decision");
            if (previous_sequence || !session->authorize(error)) return false;
        }
        if (!session->load_record(result.progress, error)) return false;
        const auto& record = result.progress;
        if (record.journal_version != 3)
            return refuse("complete rollback requires CDC3 evidence; legacy decisions cannot be upgraded by this command");
        if (!decision.empty() && decision != record.authorization.decision_id)
            return refuse("the original rollback decision changed between actions; preserve both histories");
        decision = record.authorization.decision_id;
        if (record.sequence <= previous_sequence)
            return refuse("rollback made no durable progress; do not retry an action");
        previous_sequence = record.sequence;
        if (record.phase == Phase::LayoutConfirmed || record.phase == Phase::RollbackVerified)
            return session->finalize_rollback(result.finalization, error);
        const bool output_probe_not_ready = record.phase == Phase::OutputsDrained &&
            record.desktop_execution.recorded && record.desktop_execution.receipt_valid &&
            (record.desktop_execution.request.submission == DisplayLayoutRestoreSubmission::NotSubmitted ||
             record.desktop_execution.request.submission == DisplayLayoutRestoreSubmission::WorkerNeverStarted) &&
            !record.desktop_execution.request.system_error;
        if (output_probe_not_ready) {
            if (record.desktop_execution.request.submission == DisplayLayoutRestoreSubmission::WorkerNeverStarted &&
                never_started_retries++ != 0)
                return refuse("the output worker could not be resumed twice; its durable no-start receipt is safe to retry in a later approved invocation");
            if (output_probe_retries == 3)
                return refuse("original outputs are still unavailable after bounded read-only probes; the same decision can be continued later");
            Sleep(200);
            auto guard = session->restore_next_desktop(error);
            session.reset();
            if (!guard) return false;
            const auto waited = guard->release_and_wait(remaining(), error);
            if (waited == DisplayCompensationGuardWait::Pending) {
                result.pending = true;
                return refuse("output-presence probe remains independently supervised; no display write was submitted");
            }
            if (waited != DisplayCompensationGuardWait::Released) return false;
            guard.reset();
            ++output_probe_retries;
            continue;
        }
        if (record.phase == Phase::AdapterDrained && record.execution.recorded && record.execution.receipt_valid &&
            record.execution.request.submission == DisplayAdapterRestoreSubmission::WorkerNeverStarted) {
            if (never_started_retries++ != 0)
                return refuse("the adapter worker could not be resumed twice; its durable no-start receipt is safe to retry in a later approved invocation");
            auto guard = session->restore_next_adapter(error);
            session.reset();
            if (!guard) return false;
            const auto waited = guard->release_and_wait(remaining(), error);
            if (waited == DisplayCompensationGuardWait::Pending) {
                result.pending = true;
                return refuse("the safely retried adapter stage remains independently supervised after caller timeout");
            }
            if (waited != DisplayCompensationGuardWait::Released) return false;
            guard.reset();
            continue;
        }
        if (record.phase == Phase::LayoutDrained && record.desktop_execution.recorded &&
            record.desktop_execution.receipt_valid &&
            record.desktop_execution.request.submission == DisplayLayoutRestoreSubmission::WorkerNeverStarted) {
            if (never_started_retries++ != 0)
                return refuse("the layout worker could not be resumed twice; its durable no-start receipt is safe to retry in a later approved invocation");
            auto guard = session->restore_next_desktop(error);
            session.reset();
            if (!guard) return false;
            const auto waited = guard->release_and_wait(remaining(), error);
            if (waited == DisplayCompensationGuardWait::Pending) {
                result.pending = true;
                return refuse("the safely retried layout stage remains independently supervised after caller timeout");
            }
            if (waited != DisplayCompensationGuardWait::Released) return false;
            guard.reset();
            continue;
        }
        if (record.phase == Phase::AdapterDrained) {
            if (!session->confirm_drained_adapter(error)) return false;
            continue;
        }
        if (record.phase == Phase::OutputsDrained || record.phase == Phase::LayoutDrained) {
            if (!session->confirm_drained_desktop(error)) return false;
            continue;
        }
        uint32_t adapter = UINT32_MAX;
        Phase desktop = Phase::Authorized;
        if (!remaining()) {
            result.pending = true;
            return refuse("rollback wait expired before a new action; retain the original decision for later continuation");
        }
        std::unique_ptr<DisplayDriverCompensationGuard> guard;
        if (next_display_driver_compensation_adapter(record, adapter, nullptr))
            guard = session->restore_next_adapter(error);
        else if (next_display_driver_compensation_desktop(record, desktop, nullptr))
            guard = session->restore_next_desktop(error);
        else
            return refuse("the recorded action is unresolved; explicit rollback approval never replays an unknown intent");
        session.reset();
        if (!guard) return false;
        const auto waited = guard->release_and_wait(remaining(), error);
        if (waited == DisplayCompensationGuardWait::Pending) {
            result.pending = true;
            return refuse("rollback remains supervised after the caller timeout; no second action was launched");
        }
        if (waited != DisplayCompensationGuardWait::Released) return false;
        guard.reset();
    }
    return refuse("rollback exceeded the bounded original journal plan; preserve all evidence");
}
int execute_display_driver_compensation_command(const VdisplayCommand& command,
    const std::function<void(const std::string&)>& log) {
    const bool metadata = command.action == VdisplayAction::FinalizeCompensation;
    if (!log) return kVdisplayExitUsage;
    if (!command.error.empty() || (command.action != VdisplayAction::Compensate && !metadata) ||
        command.operation_id.size() != 32 || !std::all_of(command.operation_id.begin(), command.operation_id.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }) || (metadata ? command.approve_rollback : !command.approve_rollback) ||
        !command.package_dir.empty() || command.acknowledge_abandoned_uninstall || command.acknowledge_unchanged_install) {
        log("usage: explicit rollback and archival require separate commands, approval and the exact operation ID");
        return kVdisplayExitUsage;
    }
    if (!process_is_elevated_administrator()) {
        log("administrator privileges are required for explicit uninstall rollback"); return kVdisplayExitUsage;
    }
    DisplayDriverCompensationRunResult result;
    std::string error;
    log(std::string(metadata ? "resume recorded rollback archival operation=" : "explicit rollback approval operation=") + command.operation_id);
    const bool done = metadata
        ? resume_display_driver_compensation_finalization(command.operation_id, result.finalization, &error)
        : run_display_driver_compensation_rollback(command.operation_id, command.approve_rollback, 120000, result, &error);
    if (result.persistent_mode_archived) log("archived previously completed persistent-mode recovery; no mode request was executed");
    if (result.topology_archived) log("archived previously completed topology recovery; no topology request was executed");
    if (!done || !result.finalization.retired) {
        log("rollback remains pending operation=" + command.operation_id +
            " decision=" + result.progress.authorization.decision_id +
            " wait_expired=" + (result.pending ? "true" : "false") + " detail=" + error);
        log("preserve all journals; finalize-compensation only resumes an already recorded final decision; no unknown request may be replayed");
        return kVdisplayExitInstall;
    }
    log("recorded rollback archived operation=" + result.finalization.operation_id +
        " decision=" + result.finalization.authorization.decision_id +
        " verified_at=" + result.finalization.verified_at + " historical_result=true");
    return kVdisplayExitOk;
}
} // namespace chast
