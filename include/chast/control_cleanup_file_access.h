#pragma once

#include "chast/control_cleanup_journal.h"
#include "chast/file_access_owner.h"
#include "chast/control_cleanup_barrier.h"

namespace chast {
bool encode_file_access_preparation(const FileAccessPreparation&, std::vector<uint8_t>&, std::string*);
bool encode_file_access_intent(const FileAccessIntent&, std::vector<uint8_t>&, std::string*);
bool encode_file_access_result(const FileAccessResult&, std::vector<uint8_t>&, std::string*);
bool encode_file_access_borrow(const FileAccessBorrowBinding&, std::vector<uint8_t>&, std::string*);
class ControlCleanupFileAccessJournal : public std::enable_shared_from_this<ControlCleanupFileAccessJournal> {
public:
    static std::shared_ptr<ControlCleanupFileAccessJournal> allocate(std::shared_ptr<ControlCleanupJournal>,
        const ControlCleanupContext&, uint64_t, std::string*);
    ~ControlCleanupFileAccessJournal();
    FileAccessObserver observer();
    bool bind_original();
    bool register_call(const std::shared_ptr<ControlCleanupBarrierJournal>&, std::string*);
    bool register_scope(const std::shared_ptr<ControlCleanupFileAccessScopeJournal>&, std::string*);
    bool default_process() const;
    bool begin_retirement(std::string*);
    bool complete_retirement(const FileAccessCleanupStatus&, std::string*);
    bool retire_unused(std::string*);
    bool verified() const;
    const std::string& object_id() const;
    uint64_t resource_id() const;
private:
    struct Impl;
    explicit ControlCleanupFileAccessJournal(std::unique_ptr<Impl>);
    bool prepare_owner(const FileAccessPreparation&);
    bool prepare(const FileAccessIntent&);
    bool not_submitted(const FileAccessIntent&);
    bool complete(const FileAccessResult&);
    FileAccessRecovery recover_cleanup(uint64_t);
    std::unique_ptr<Impl> impl_;
};
} // namespace chast
