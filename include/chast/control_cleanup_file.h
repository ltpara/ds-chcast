#pragma once
#include "chast/control_cleanup_journal.h"
#include "chast/file_owner.h"

namespace chast {
class ControlCleanupDirectoryBorrowJournal;
class ControlCleanupReceiveJournal;
class ControlCleanupSourceJournal;
class ControlCleanupReceiveRecoveryClaim;
class ControlCleanupReceiveResumeClaim;
class HostSecurity;
namespace detail { struct ReceiveResumeRevocation; }
bool encode_control_cleanup_file_preparation(const FileObjectPreparation&, ControlCleanupResourceKind,
    std::vector<uint8_t>&, std::string*);
bool encode_control_cleanup_file_intent(const FileObjectIntent&, std::vector<uint8_t>&, std::string*);
bool encode_control_cleanup_file_result(const FileObjectResult&, std::vector<uint8_t>&, std::string*);
class ControlCleanupFileJournal : public std::enable_shared_from_this<ControlCleanupFileJournal> {
public:
    static std::shared_ptr<ControlCleanupFileJournal> allocate(std::shared_ptr<ControlCleanupJournal>,
        const ControlCleanupContext&, uint64_t, ControlCleanupResourceKind, FileObjectMode, std::string*);
    // Read-only reopen of exactly one claimed original body/sidecar. This
    // cannot synthesize ordinary admission or create a temporary file.
    static std::shared_ptr<ControlCleanupFileJournal> allocate_recovery_source(
        const std::shared_ptr<ControlCleanupReceiveRecoveryClaim>&, const std::shared_ptr<HostSecurity>&,
        bool sidecar, std::function<int64_t()> clock, std::string*);
    ~ControlCleanupFileJournal();
    FileObjectObserver observer();
    bool bind_original();
    bool begin_retirement(std::string*);
    bool complete_retirement(const FileObjectCleanupStatus&, std::string*);
    bool retire_unused(std::string*);
    bool verified() const;
    bool native_verified() const;
    bool native_opened() const;
    bool attach_parent(const std::shared_ptr<IOriginalDirectoryBorrow>&);
    bool attach_parent_plan(const std::shared_ptr<ControlCleanupDirectoryBorrowJournal>&);
    bool attach_cleanup_barrier(const std::shared_ptr<ControlCleanupBarrierJournal>&, std::string*);
    bool attach_receive(const std::shared_ptr<ControlCleanupReceiveJournal>&, std::string*);
    bool sidecar_source(FileReceiveSidecarBinding&, std::string*) const;
    bool attach_sidecar(const std::shared_ptr<ControlCleanupReceiveJournal>&, const std::shared_ptr<ControlCleanupFileJournal>&,
        const FileReceiveSidecarBinding&, std::string*);
    bool sidecar_evidence(FileReceiveSidecarBinding&, std::vector<uint8_t>&) const;
    bool checkpoint_evidence(const FileReceiveCheckpoint&, std::vector<uint8_t>&) const;
    bool attach_source(const std::shared_ptr<ControlCleanupSourceJournal>&, const FileAccessScopeUse&, std::string*);
    bool source_evidence(const FileSourceBinding&, FileSourceNativeEvidence&, std::string*) const;
    const std::string& object_id() const;
    uint64_t resource_id() const;
private:
    friend class ControlCleanupReceiveResume;
    static std::shared_ptr<ControlCleanupFileJournal> allocate_resume_file(
        const std::shared_ptr<ControlCleanupReceiveResumeClaim>&, const std::shared_ptr<HostSecurity>&,
        bool sidecar, std::function<int64_t()> clock, const std::shared_ptr<detail::ReceiveResumeRevocation>&, std::string*);
    bool confirm_resume_prefix(uint64_t offset, const std::array<uint8_t, 32>&, std::string*);
    bool resume_flush_evidence(uint64_t offset, uint64_t& sequence, std::vector<uint8_t>&, std::string*) const;
    bool confirm_resume_publication(std::string*);
    bool resume_publication_evidence(std::vector<uint8_t>&, std::string*) const;
    struct Impl;
    explicit ControlCleanupFileJournal(std::unique_ptr<Impl>);
    bool prepare_owner(const FileObjectPreparation&);
    bool prepare(const FileObjectIntent&);
    bool not_submitted(const FileObjectIntent&);
    bool complete(const FileObjectResult&);
    FileObjectRecovery recover_cleanup(uint64_t);
    std::unique_ptr<Impl> impl_;
};
}
