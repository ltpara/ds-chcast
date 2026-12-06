#pragma once
#include "chast/control_cleanup_journal.h"
#include "chast/file_access_scope.h"

namespace chast {
bool encode_file_access_scope_preparation(const FileAccessScopePreparation&, std::vector<uint8_t>&, std::string*);
bool encode_file_access_scope_intent(const FileAccessScopeIntent&, std::vector<uint8_t>&, std::string*);
bool encode_file_access_scope_result(const FileAccessScopeResult&, std::vector<uint8_t>&, std::string*);
class ControlCleanupFileAccessScopeJournal : public std::enable_shared_from_this<ControlCleanupFileAccessScopeJournal> {
public:
    static std::shared_ptr<ControlCleanupFileAccessScopeJournal> allocate(std::shared_ptr<ControlCleanupJournal>,
        const ControlCleanupContext&, FileAccessScopeBinding, std::string*);
    ~ControlCleanupFileAccessScopeJournal();
    FileAccessScopeObserver observer();
    bool bind_original();
    bool begin_retirement(std::string*);
    bool complete_retirement(const FileAccessScopeStatus&, std::string*);
    bool retire_unused(std::string*);
    bool verified() const;
    bool belongs_to(const std::shared_ptr<ControlCleanupJournal>&, const ControlCleanupContext&) const;
    const FileAccessScopeBinding& binding() const;
    uint64_t resource_id() const;
    const std::string& object_id() const;
    std::vector<uint8_t> evidence() const;
private:
    struct Impl;
    explicit ControlCleanupFileAccessScopeJournal(std::unique_ptr<Impl>);
    bool prepare_owner(const FileAccessScopePreparation&);
    bool prepare(const FileAccessScopeIntent&);
    bool not_submitted(const FileAccessScopeIntent&);
    bool complete(const FileAccessScopeResult&);
    bool prepare_restore(const FileAccessRestorePreparation&, const FileAccessScopeIntent&);
    bool complete_restore(const FileAccessScopeResult&);
    bool recover_cleanup();
    std::unique_ptr<Impl> impl_;
};
} // namespace chast
