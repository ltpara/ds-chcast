#pragma once
#include "chast/control_cleanup_journal.h"
#include "chast/directory_owner.h"

namespace chast {
// A logical child lease has its own durable resource. It contains no invented
// Windows API returns, and can settle only against the original child's proof.
class ControlCleanupDirectoryBorrowJournal {
public:
    static std::shared_ptr<ControlCleanupDirectoryBorrowJournal> allocate(std::shared_ptr<ControlCleanupJournal>,
        const ControlCleanupContext&, uint64_t resource, ControlCleanupResourceKind,
        uint64_t parent_resource, const std::string& parent_object, DirectoryChildRef, std::string*);
    ~ControlCleanupDirectoryBorrowJournal();
    bool prepare(const DirectoryBorrowBinding&);
    bool complete(const DirectoryBorrowBinding&);
    bool retire_unused();
    bool verified() const;
    uint64_t resource_id() const;
    const std::string& object_id() const;
private:
    struct Impl;
    explicit ControlCleanupDirectoryBorrowJournal(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};
}
