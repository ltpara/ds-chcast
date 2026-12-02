#pragma once
#include "win/display_driver_lifecycle_store.h"
#include "win/display_recovery_identity.h"

namespace chast {
class DisplayDriverRecoveryReservation;
constexpr uint64_t kMaxDisplayDriverCompensationFrames = 92;
enum class DisplayAdapterRestoreSubmission : UINT {
    NotSubmitted, Submitted, SubmissionFailed, RestartRequired, ResultUnknown, WorkerNeverStarted,
};
struct DisplayAdapterRestoreResult {
    DisplayAdapterRestoreSubmission submission = DisplayAdapterRestoreSubmission::NotSubmitted;
    DWORD system_error = ERROR_SUCCESS;
    bool install_flags_known = false;
    bool restart_required = false;
};
// Recorded only after the coordinator independently observes the whole Job
// drained. Missing/invalid receipts never become successful device requests.
struct DisplayAdapterExecutionResult {
    bool recorded = false;
    bool worker_exit_known = false;
    DWORD worker_exit_code = 0;
    bool receipt_valid = false;
    DisplayAdapterRestoreResult request;
};
bool display_adapter_execution_result_valid(const DisplayAdapterExecutionResult& result);
bool display_adapter_execution_allows_confirmation(const DisplayAdapterExecutionResult& result, std::string* error);
enum class DisplayLayoutRestoreSubmission : UINT {
    NotSubmitted, AlreadyRestored, Submitted, SubmissionFailed, WorkerNeverStarted,
};
// Reserved coordinator receipt for a CREATE_SUSPENDED worker that could not
// be resumed and was confirmed terminated before entering its entry point.
constexpr DWORD kDisplayCompensationWorkerNeverStartedExitCode = 0xE0000001u;
struct DisplayLayoutRestoreResult {
    DisplayLayoutRestoreSubmission submission = DisplayLayoutRestoreSubmission::NotSubmitted;
    DWORD system_error = ERROR_SUCCESS;
};
struct DisplayDesktopExecutionResult {
    bool recorded = false;
    bool worker_exit_known = false;
    DWORD worker_exit_code = 0;
    bool receipt_valid = false;
    DisplayLayoutRestoreResult request;
};
bool display_desktop_execution_result_valid(const DisplayDesktopExecutionResult& result);
bool display_desktop_execution_allows_confirmation(const DisplayDesktopExecutionResult& result,
    bool layout, std::string* error);
enum class DisplayDriverCompensationPhase : UINT {
    Authorized = 1,
    AdapterIntent, AdapterDrained, AdapterConfirmed,
    OutputsIntent, OutputsDrained, OutputsConfirmed,
    LayoutIntent, LayoutDrained, LayoutConfirmed, RollbackVerified,
};
struct DisplayDriverCompensationObservation {
    VirtualDisplayProbe inventory;
    std::vector<VirtualDisplayAdapterRuntime> runtime;
    std::vector<uint8_t> topology;
    std::string verified_package_sha256;
    VirtualDisplayInstallRecord ownership;
};
struct DisplayDriverCompensationState {
    UINT journal_version = 0;
    std::string operation_id;
    DisplayDriverLifecycleAcknowledgment authorization;
    DisplayDriverCompensationPhase phase = DisplayDriverCompensationPhase::Authorized;
    uint64_t sequence = 0;
    uint32_t adapter_mask = 0;
    // Only Adapter* phases name an index, in the original adapter array.
    uint32_t adapter_index = UINT32_MAX;
    DisplayAdapterExecutionResult execution;
    DisplayDesktopExecutionResult desktop_execution;
    DisplayDriverCompensationObservation observation;
};
// Internal persistence boundary, not a device-execution capability. The
// coordinator must collect stable observations under package/display locks,
// obtain an explicit operator request and recheck context immediately before
// side effects. Writes/reopen also compare the current process's boot/login
// with the original CUT2 context; this does not grant a device capability.
// This code records no automatic retry and never launches a driver command.
// requested_operation_id must explicitly name the existing uninstall.
// lifecycle must remain held by its exclusive writer (open/create lifecycle
// store) throughout every call. Observations are supplied by the coordinator;
// this persistence layer cannot attest to when/how they were collected.
HANDLE authorize_display_driver_compensation_store(HANDLE lifecycle,
    const std::string& requested_operation_id,
    const DisplayDriverCompensationObservation& observed, std::string* error);
HANDLE open_display_driver_compensation_store(HANDLE lifecycle,
    const std::string& operation_id, std::string* error);
// Coordinator recovery may reopen the source journal while its own pending
// marker exists only through the exact reservation that retains lifecycle.
HANDLE open_display_driver_compensation_store(const DisplayDriverRecoveryReservation& reservation,
    HANDLE lifecycle, const std::string& operation_id, std::string* error);
bool load_display_driver_compensation_store(HANDLE file, HANDLE lifecycle,
    DisplayDriverCompensationState& state, std::string* error);
// CDC3 also records separate output/layout results. Confirmed inherits its
// Drained result unchanged and requires effects. CDC1 is read-only; CDC2 may
// continue adapter actions only, never infer missing desktop request evidence.
// Every adapter/output/layout action has its own Drained boundary. The caller
// must independently supervise the worker before recording it. The APIs read
// boot/login identity around validation but do not acquire package/display
// leases or establish the freshness of caller-supplied device observations.
bool append_display_driver_compensation_store(HANDLE file, HANDLE lifecycle,
    DisplayDriverCompensationPhase phase, uint32_t adapter_index,
    const DisplayDriverCompensationObservation& observed, std::string* error,
    const DisplayAdapterExecutionResult* execution = nullptr,
    const DisplayDesktopExecutionResult* desktop_execution = nullptr);
struct DisplayDriverCompensationFinalization {
    std::string operation_id;
    DisplayDriverLifecycleAcknowledgment authorization;
    std::string verified_at;
    bool retired = false;
};
// Requires a fresh RollbackVerified observation under retained package/display
// capabilities. Publishes an immutable CCF1 rollback decision before archiving
// either original journal. The caller must freeze/release its session even on
// failure: one or both handles may now name their operation-specific archive.
bool finalize_display_driver_compensation_store(HANDLE file, HANDLE lifecycle,
    DisplayDriverCompensationFinalization& result, std::string* error);
// Explicit, idempotent metadata recovery for an already published CCF1 decision.
// Validates both complete journal chains and file identities. Never observes or
// changes devices, and cannot authorize another action or create a decision.
// May finish archival in a later login/boot for the same elevated actor; the
// result describes the recorded verification time, not the current desktop.
bool resume_display_driver_compensation_finalization(const std::string& operation_id,
    DisplayDriverCompensationFinalization& result, std::string* error);
struct DisplayDriverRecoveryBinding {
    std::string operation_id;
    DisplayDriverLifecycleAcknowledgment authorization;
    uint64_t compensation_sequence = 0;
    DisplayRecoveryReference recovery;
};
// CDB1 is an immutable, protected observation binding, not a new approval or
// execution/ordering decision. Caller retains exclusive original CDL3/CDC3 and
// desktop handles. Requires an existing original CDC3 administrator decision,
// matching boot/login and an identified non-terminal desktop transaction.
// The fixed archive path derives only from validated IDs; no pending is cleared
// and none of the ordinary recovery exclusions is bypassed by creating it.
// Once published, retries validate that same binding; never overwrite it.
bool bind_display_driver_recovery_reference(HANDLE lifecycle, HANDLE compensation, HANDLE recovery,
    DisplayRecoveryKind kind, const std::string& operation_id, const std::string& decision_id,
    DisplayDriverRecoveryBinding& binding, std::string* error);
// Reopens the protected CDB1 using explicit original IDs and held journals.
// Exact validation rejects even append-only progress; allow_progress validates
// the saved prefix and complete subsequent journal without authorizing actions.
bool validate_display_driver_recovery_binding(HANDLE lifecycle, HANDLE compensation, HANDLE recovery,
    DisplayRecoveryKind kind, const std::string& operation_id, const std::string& decision_id,
    const std::string& recovery_transaction_id, bool allow_progress,
    DisplayDriverRecoveryBinding& binding, std::string* error);
// Coordinator-only read path. The reservation must retain these exact source
// and selected dependency handles; ordinary callers cannot bypass the pending
// coordinator exclusion by setting a flag.
bool validate_display_driver_recovery_binding(const DisplayDriverRecoveryReservation& reservation,
    HANDLE lifecycle, HANDLE compensation, HANDLE recovery, DisplayRecoveryKind kind,
    const std::string& operation_id, const std::string& decision_id,
    const std::string& recovery_transaction_id, bool allow_progress,
    DisplayDriverRecoveryBinding& binding, std::string* error);
} // namespace chast
