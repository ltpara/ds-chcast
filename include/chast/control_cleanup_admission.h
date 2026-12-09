#pragma once

#include "chast/control_cleanup_input.h"
#include "chast/control_cleanup_power.h"
#include "chast/control_cleanup_block_input.h"
#include "chast/control_cleanup_wallpaper.h"
#include "chast/control_cleanup_directory.h"
#include "chast/control_cleanup_file.h"
#include "chast/control_cleanup_file_access.h"
#include "chast/control_cleanup_file_access_scope.h"
#include "chast/control_cleanup_barrier.h"
#include "chast/control_cleanup_receive.h"
#include "chast/control_cleanup_source.h"
#include "chast/control_cleanup_recovery_lineage.h"
#include "chast/control_cleanup_adjudication.h"
#include "chast/control_cleanup_receipt.h"
#include "chast/file_cleanup.h"
#include "chast/host_security.h"
#include "chast/quic.h"
#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace chast {

class ControlCleanupFileTreeRecovery;
class ControlCleanupFileSourceRecovery;

struct ControlCleanupProof {
    bool observed = false;
    bool complete = false;
    std::vector<uint8_t> evidence;
};

// The original admitted owner survives its QUIC connection. Readers must hold
// actual backend observations; an absent UI/ledger row is never evidence.
class ControlCleanupAdmission final : public QuicClientAdmission, public std::enable_shared_from_this<ControlCleanupAdmission> {
public:
    ~ControlCleanupAdmission();
    InputSideEffectObserver input_observer() override;
    Error begin_application() override;
    Error begin_cleanup() override;
    void retain_input_cleanup(std::function<InputCleanupStatus()>) override;
    Error observe_cleanup(const InputCleanupStatus&, const QuicTransportCleanupStatus&) override;
    bool attach_resource_proof(ControlCleanupResourceKind, std::function<ControlCleanupProof()>);
    bool prepare_power_request(bool keep_display_on, PowerRequestObserver&, std::string* error);
    bool accept_power_request(const std::shared_ptr<ISessionPowerRequest>&, std::string* error);
    bool prepare_block_input(BlockInputObserver&, std::string* error);
    bool prepare_wallpaper_lease(std::shared_ptr<ControlCleanupWallpaperLeaseJournal>&,
        std::function<bool(std::shared_ptr<IControlCleanupWallpaperLeaseOwner>)>&, std::string*);
    bool prepare_wallpaper_baseline(WallpaperObserver&, std::shared_ptr<ControlCleanupWallpaperJournal>&, std::string*);
    bool accept_wallpaper_baseline(const std::shared_ptr<ControlCleanupWallpaperJournal>&,
        const std::shared_ptr<IObservedWallpaperRemoval>&, std::string*);
    bool prepare_cleanup_barrier(ControlCleanupResourceKind, uint64_t generation, std::function<CleanupBarrierProof()>,
        std::shared_ptr<ControlCleanupBarrierJournal>&, std::string*);
    bool prepare_directory(ControlCleanupResourceKind, DirectoryObserver&,
        std::shared_ptr<ControlCleanupDirectoryJournal>&, std::string*, const std::shared_ptr<ControlCleanupDirectoryJournal>& parent = {},
        const std::shared_ptr<ControlCleanupBarrierJournal>& barrier = {}, const std::wstring& child_name = {});
    bool accept_directory(const std::shared_ptr<ControlCleanupDirectoryJournal>&,
        const std::shared_ptr<IObservedDirectory>&, std::string*);
    bool prepare_file_object(ControlCleanupResourceKind, FileObjectMode, FileObjectObserver&,
        std::shared_ptr<ControlCleanupFileJournal>&, std::string*, const std::shared_ptr<ControlCleanupDirectoryJournal>& parent = {},
        const std::shared_ptr<ControlCleanupBarrierJournal>& barrier = {});
    bool accept_file_object(const std::shared_ptr<ControlCleanupFileJournal>&,
        const std::shared_ptr<IObservedFileObject>&, std::string*);
    bool prepare_file_access(FileAccessObserver&, std::shared_ptr<ControlCleanupFileAccessJournal>&, std::string*);
    bool accept_file_access(const std::shared_ptr<ControlCleanupFileAccessJournal>&,
        const std::shared_ptr<IObservedFileAccess>&, std::string*);
    std::shared_ptr<IOriginalFileAccessBorrow> borrow_file_access(const std::shared_ptr<ControlCleanupFileAccessJournal>&,
        const std::shared_ptr<IObservedFileAccess>&, const std::shared_ptr<ControlCleanupBarrierJournal>&, std::string*);
    bool prepare_file_access_scope(const std::shared_ptr<IOriginalFileAccessBorrow>&, FileAccessScopeObserver&,
        std::shared_ptr<ControlCleanupFileAccessScopeJournal>&, std::string*);
    bool accept_file_access_scope(const std::shared_ptr<ControlCleanupFileAccessScopeJournal>&,
        const std::shared_ptr<IObservedFileAccessScope>&, std::string*);
    bool prepare_file_source(const FileSourceRequest&, const FileAccessScopeUse&, FileObjectObserver&,
        std::shared_ptr<ControlCleanupFileJournal>&, FileSourceObserver&, std::shared_ptr<ControlCleanupSourceJournal>&, std::string*);
    bool prepare_staging_receive(const FileReceiveOfferBinding&, const std::shared_ptr<ControlCleanupDirectoryJournal>&,
        const std::shared_ptr<ControlCleanupBarrierJournal>&, FileObjectObserver&, std::shared_ptr<ControlCleanupFileJournal>&,
        FileReceiveObserver&, std::shared_ptr<ControlCleanupReceiveJournal>&, std::string*, bool sidecar_required = false,
        FileObjectApiProvider sidecar_api = {}, const std::shared_ptr<ControlCleanupDirectoryJournal>& sidecar_parent = {});
    // Retires one original clipboard staging generation without waiting for the
    // whole session. Its directories, files and receivers stay owned here and
    // each keeps its own durable terminal proof; the owner's final disposition,
    // session retirement and archival are never published by this call. Sealing
    // the generation's lifetime barrier is part of the retirement, so the
    // caller must first publish whatever its barrier reader still observes.
    bool retire_staging_tree(const std::shared_ptr<ControlCleanupBarrierJournal>&, std::string*);
    // Aggregate observation of one retired generation. It stays incomplete
    // until every directory, file and receiver of that barrier is verified, so
    // a caller can keep driving retry() while the original session is online.
    FileCleanupObservation observe_staging_tree(const std::shared_ptr<ControlCleanupBarrierJournal>&);
    Error retry();
    bool verified() const;
    const ControlCleanupContext& context() const;
private:
    friend class ControlCleanupCoordinator;
    struct Impl;
    explicit ControlCleanupAdmission(std::unique_ptr<Impl>);
    Error prepare(bool input);
    std::unique_ptr<Impl> impl_;
};

// One trusted writer for the listener and all of its viewer workers. The root
// is provisioned by the trusted producer/broker, never by the viewer or policy
// JSON. Old process obligations block admission until trusted recovery exists.
class ControlCleanupCoordinator {
public:
    explicit ControlCleanupCoordinator(std::shared_ptr<ControlCleanupJournal>,
        WallpaperApiProvider wallpaper_api = {}, WallpaperDesktopProvider wallpaper_desktop = {});
    ~ControlCleanupCoordinator();
    ControlCleanupCoordinator(const ControlCleanupCoordinator&) = delete;
    ControlCleanupCoordinator& operator=(const ControlCleanupCoordinator&) = delete;
    QuicAdmissionResult prepare(const ControlCleanupContext&, bool input);
    void retry();
    size_t retained() const;
    // Read-only reconstruction of unfinished durable transactions. The scan
    // never creates a claim, changes a journal frame, or invokes a resource
    // backend. A producer observation may report "not ready" when the exact
    // original process is still alive or its exit cannot be proved.
    ControlCleanupRecoveryStatus recovery_status() const;
    // Builds stable, redacted host receipts from one validated journal point.
    // The snapshots describe original obligations; they do not create or
    // promote native cleanup evidence.
    std::vector<ControlRoleReceiptSnapshot> control_role_receipts(
        const std::string& reporting_runtime) const;
    // Reconstruct and atomically adjudicate one complete departed lineage.
    // The worker creates the owner context and retains all journal/security
    // capabilities; callers supply only the signed ticket proof and target.
    std::shared_ptr<ControlCleanupAdjudicationClaim> adjudicate(
        const std::string& original_session, const ClientHello& hello,
        const std::string& peer_address, const HostSecurity::TicketRequest& ticket,
        HostSecurity&, int64_t now, std::string* error);
    // Starts the worker-owned ClipboardStaging participant coordinator for an
    // already published claim. A pending result is still a valid recovery
    // object; callers inspect its status instead of treating claim publication
    // as resource completion.
    std::shared_ptr<ControlCleanupFileTreeRecovery> recover_file_tree(
        const std::shared_ptr<ControlCleanupAdjudicationClaim>&,
        const std::shared_ptr<HostSecurity>&, std::function<int64_t()>, std::string* error);
    std::shared_ptr<ControlCleanupFileSourceRecovery> recover_file_sources(
        const std::shared_ptr<ControlCleanupAdjudicationClaim>&,
        const std::shared_ptr<HostSecurity>&, std::function<int64_t()>, std::string* error);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chast
