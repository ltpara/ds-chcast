#pragma once
#include "chast/control_cleanup_journal.h"
#include "chast/directory_owner.h"

namespace chast {
class ControlCleanupDirectoryBorrowJournal;
bool encode_control_cleanup_directory_preparation(const DirectoryPreparation&, ControlCleanupResourceKind,
    std::vector<uint8_t>&, std::string*);
bool encode_control_cleanup_directory_intent(const DirectoryIntent&, std::vector<uint8_t>&, std::string*);
bool encode_control_cleanup_directory_result(const DirectoryResult&, std::vector<uint8_t>&, std::string*);
class ControlCleanupDirectoryJournal : public std::enable_shared_from_this<ControlCleanupDirectoryJournal> {
public:
    static std::shared_ptr<ControlCleanupDirectoryJournal> allocate(std::shared_ptr<ControlCleanupJournal>,
        const ControlCleanupContext&, uint64_t resource, ControlCleanupResourceKind, std::string*);
    ~ControlCleanupDirectoryJournal();
    DirectoryObserver observer();
    bool bind_original();
    bool begin_retirement(std::string*);
    bool complete_retirement(const DirectoryCleanupStatus&, std::string*);
    bool retire_unused(std::string*);
    bool verified() const;
    bool native_verified() const;
    bool attach_parent(const std::shared_ptr<IOriginalDirectoryBorrow>&);
    bool attach_parent_plan(const std::shared_ptr<ControlCleanupDirectoryBorrowJournal>&);
    bool name_child(const std::wstring&, std::string*);
    bool attach_cleanup_barrier(const std::shared_ptr<ControlCleanupBarrierJournal>&, std::string*);
    bool register_borrow(const std::shared_ptr<ControlCleanupDirectoryBorrowJournal>&);
    bool authorize_borrow(const DirectoryBorrowBinding&) const;
    const std::string& object_id() const;
    uint64_t resource_id() const;
private:
    struct Impl;
    explicit ControlCleanupDirectoryJournal(std::unique_ptr<Impl>);
    bool prepare_owner(const DirectoryPreparation&);
    bool prepare(const DirectoryIntent&);
    bool not_submitted(const DirectoryIntent&);
    bool complete(const DirectoryResult&);
    DirectoryRecovery recover_cleanup(uint64_t);
    std::unique_ptr<Impl> impl_;
};
}
