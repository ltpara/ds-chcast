#pragma once
#include "win/display_driver_compensation_store.h"
#include "win/display_driver_compensation_guard.h"
#include <memory>

namespace chast {
struct DisplayCompensationDesktopRetirement {
    bool persistent_mode = false;
    bool topology = false;
};
// Shared observation path for preparation and the independent executor. This
// acquires no capabilities; callers must retain validated package/journal and
// topology handles, and serialize all access to shared journal file positions.
bool collect_display_driver_compensation_observation(const DisplayDriverLifecycleState& original,
    const DisplayDriverCompensationState* progress, const std::string& verified_digest,
    DisplayDriverCompensationObservation& observed, DisplayDriverCompensationAssessment& assessment, std::string* error);
// Internal preparation owner for the compensation executor. Holds the
// original lifecycle, optional compensation journal, local display reservation and verified
// package together. Observation and authorization do not run commands;
// restore_next_adapter explicitly requests independent one-adapter execution.
// restore_next_desktop explicitly requests one supervised output/layout stage.
// finalize_rollback explicitly verifies and jointly archives completed journals.
// Methods are confined to the preparing thread; dropping the object releases
// resources but never deletes a pending journal or replays an unknown action.
class DisplayDriverCompensationSession {
public:
    ~DisplayDriverCompensationSession();
    DisplayDriverCompensationSession(const DisplayDriverCompensationSession&) = delete;
    DisplayDriverCompensationSession& operator=(const DisplayDriverCompensationSession&) = delete;
    // Opens only an existing, exact uninstall. Existing compensation evidence
    // is inspected without advancing it. A missing package or conflicting
    // desktop/recovery owner refuses preparation and releases acquired locks.
    // An explicit non-null retirement result allows metadata-only archival of
    // complete desktop terminal records after binding the original lifecycle
    // and context. Unresolved desktop actions remain excluded; partial archive
    // progress is reported even when a later dependency refuses preparation.
    static std::unique_ptr<DisplayDriverCompensationSession> prepare(
        const std::string& operation_id, std::string* error,
        DisplayCompensationDesktopRetirement* finish_completed_desktop_records = nullptr);
    // Each call collects fresh, stable observations under the retained locks;
    // a returned snapshot is diagnostic data, never a device capability.
    bool observe(DisplayDriverCompensationObservation& observed,
        DisplayDriverCompensationAssessment& assessment, std::string* error);
    // Separate explicit operator decision. Recollects evidence before CDC3
    // publication. An existing decision cannot be replaced/re-authorized.
    bool authorize(std::string* error);
    // Reads CDC1/CDC2/CDC3 evidence; observe performs current progress checks.
    bool load_record(DisplayDriverCompensationState& record, std::string* error);
    // Starts independent resource custody before any future worker launch.
    // Existing decision and observations are rechecked first. Once helper
    // startup is attempted this session is frozen, including on failure or
    // timeout, because a late helper may still read shared file positions.
    // Drop this session, then prepare anew after both custodians release.
    std::unique_ptr<DisplayDriverCompensationGuard> handoff(std::string* error);
    // Explicit internal request to restore one next adapter, only from an
    // existing Authorized/AdapterConfirmed record. Unknown actions never replay.
    // Freezes this session just like handoff; no product approval UI is implied.
    std::unique_ptr<DisplayDriverCompensationGuard> restore_next_adapter(std::string* error);
    // Reopen recovery: only observe a CDC2/CDC3 drained request with trustworthy
    // persisted results and no restart obligation, then publish confirmation.
    // Never launches a worker or retries a device request. A false return
    // retains pending evidence, including after a journal flush failure.
    bool confirm_drained_adapter(std::string* error);
    // CDC3 only, after all adapters or the output stage are confirmed. Freezes
    // the session and never replays a persisted intent or drained action.
    std::unique_ptr<DisplayDriverCompensationGuard> restore_next_desktop(std::string* error);
    // Reopen and confirm only trustworthy persisted output/layout results,
    // using new observations without launching a worker or writing displays.
    bool confirm_drained_desktop(std::string* error);
    // Verify all original effects again, persist RollbackVerified, then publish
    // and archive the joint result. Once finalization starts this session is
    // frozen, even if metadata archival fails; release it before using resume.
    bool finalize_rollback(DisplayDriverCompensationFinalization& result, std::string* error);
private:
    DisplayDriverCompensationSession();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace chast
