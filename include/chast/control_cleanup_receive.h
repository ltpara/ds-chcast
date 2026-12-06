#pragma once

#include "chast/control_cleanup_journal.h"
#include "chast/file_receive_observer.h"

namespace chast {
class ControlCleanupFileJournal;
bool encode_file_receive_binding(const FileReceiveBinding&, std::vector<uint8_t>&, std::string*);
bool encode_file_receive_sidecar(const FileReceiveSidecarBinding&, std::vector<uint8_t>&, std::string*);
bool encode_file_receive_checkpoint(const FileReceiveCheckpoint&, std::vector<uint8_t>&, std::string*);
class ControlCleanupReceiveJournal : public std::enable_shared_from_this<ControlCleanupReceiveJournal> {
public:
    static std::shared_ptr<ControlCleanupReceiveJournal> allocate(std::shared_ptr<ControlCleanupJournal>,
        const ControlCleanupContext&, FileReceiveBinding, std::string*);
    ~ControlCleanupReceiveJournal();
    bool prepare(std::string*);
    bool retain_original(FileReceiveCallObservation);
    bool confirm_digest(uint64_t, const std::array<uint8_t, 32>&, std::string*);
    bool confirm_sidecar(const std::shared_ptr<ControlCleanupFileJournal>&, std::string*);
    bool confirm_checkpoint(const FileReceiveCheckpoint&, const std::shared_ptr<ControlCleanupFileJournal>&, std::string*);
    bool checkpoint_evidence(const FileReceiveCheckpoint&, std::vector<uint8_t>&) const;
    bool write_authorized() const;
    bool flush_authorized() const;
    bool publish_authorized() const;
    bool creation_authorized() const;
    void close_admission();
    bool retry_original();
    bool poll(std::string*);
    bool verified() const;
    const FileReceiveBinding& binding() const;
    bool belongs_to(const std::shared_ptr<ControlCleanupJournal>&, const ControlCleanupContext&, uint64_t, const std::string&) const;
private:
    struct Impl;
    explicit ControlCleanupReceiveJournal(std::unique_ptr<Impl>);
    bool data_authorized(bool checkpoint_flush) const;
    std::unique_ptr<Impl> impl_;
};
} // namespace chast
