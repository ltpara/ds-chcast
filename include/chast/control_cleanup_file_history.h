#pragma once
#include "chast/control_cleanup_recovery_lineage.h"
#include "chast/file_owner.h"

namespace chast {
// Native file obligations at a single complete source point. No checkpoint
// requirement; original unknown calls remain unknown. Old numeric handles
// are evidence only, never adopted by an actual recovery owner.
class ControlCleanupFileHistory {
    struct Impl;
    std::shared_ptr<const Impl> impl_;
    explicit ControlCleanupFileHistory(std::shared_ptr<const Impl>);
public:
    static std::shared_ptr<const ControlCleanupFileHistory> read(
        std::shared_ptr<const ControlCleanupRecoveryLineage>, const std::string& session, uint64_t resource, std::string*);
    static std::shared_ptr<const ControlCleanupFileHistory> read_directory(
        std::shared_ptr<const ControlCleanupRecoveryLineage>, const std::string& session, uint64_t resource, std::string*);
    ControlCleanupFileHistory(const ControlCleanupFileHistory&) = delete;
    ControlCleanupFileHistory& operator=(const ControlCleanupFileHistory&) = delete;
    const std::shared_ptr<const ControlCleanupRecoveryLineage>& lineage() const;
    const ControlCleanupResourceHistory& original() const;
    const FileObjectPreparation& preparation() const;
    const std::vector<DirectoryIdentity>& parent_chain() const;
    const FileObjectIdentity& identity() const;
    bool identity_known() const;
    bool unknown_effects() const;
    bool publication_attempted() const;
    // Every original/participant native publication name for this same file,
    // including lost result ACKs. The preparation's temporary name is first.
    const std::vector<std::wstring>& names() const;
    // CFO6's separately prepared reader, token, thread scope, restoration and
    // lifetime histories at the same sealed source point. Handles are evidence.
    const std::vector<std::shared_ptr<const ControlCleanupResourceHistory>>& source_resources() const;
    bool directory() const;
    const std::vector<DirectoryChildRef>& children() const;
    const std::vector<uint8_t>& evidence() const;
};
}
