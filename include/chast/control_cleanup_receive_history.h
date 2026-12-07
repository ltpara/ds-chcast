#pragma once

#include "chast/control_cleanup_journal.h"
#include "chast/file_receive_observer.h"

namespace chast {

// Read-only reconstruction of an acknowledged original checkpoint. This is
// evidence, never permission to open, truncate, adopt a handle or resume. A
// later owner must separately authorize a new claim and verify real files.
class ControlCleanupReceiveHistory {
    friend class ControlCleanupReceiveRecoveryClaim;
    friend class ControlCleanupReceiveVerification;
    friend class ControlCleanupReceiveResumeClaim;
    friend class ControlCleanupReceiveResumeHistory;
    bool preserved_for_claim(const ControlCleanupJournal&, const std::string&) const;
    bool transferred_for_claim(const ControlCleanupJournal&, const std::string& before, const std::string& after) const;
public:
    static std::shared_ptr<const ControlCleanupReceiveHistory> read(
        const std::shared_ptr<ControlCleanupJournal>&, const std::string& session,
        uint64_t receiver, uint64_t ordinal, std::string* error);
    ControlCleanupReceiveHistory(const ControlCleanupReceiveHistory&) = delete;
    ControlCleanupReceiveHistory& operator=(const ControlCleanupReceiveHistory&) = delete;
    const ControlCleanupContext& context() const;
    const FileReceiveCheckpoint& checkpoint() const;
    const DirectoryIdentity& payload_identity() const;
    const DirectoryIdentity& sidecar_identity() const;
    const DirectoryIdentity& payload_parent_identity() const;
    const DirectoryIdentity& sidecar_parent_identity() const;
    const std::wstring& payload_parent() const;
    const std::wstring& payload_leaf() const;
    const std::wstring& sidecar_parent() const;
    const std::wstring& sidecar_leaf() const;
    uint64_t sidecar_resource() const;
    uint64_t acknowledged_checkpoints() const;
    uint64_t chain_sequence() const;
    const std::array<uint8_t, 32>& chain_head() const;
    const std::string& recovery_session() const;
    std::vector<uint8_t> sidecar_bytes() const;
    // Includes the receiver/body/sidecar and inspected parent/borrow/barrier
    // histories; this still does not certify whole-session cleanup/authority.
    bool unresolved_effects() const;
    bool final_digest_observed() const;
    bool original_data_open() const;
    // True when the receiver's logical confirmations are settled and its
    // namespace may be terminalized from separately adjudicated native files.
    bool independently_terminalizable() const;
    bool current(const ControlCleanupJournal&) const;
    const std::vector<uint8_t>& evidence() const;
private:
    struct Impl;
    explicit ControlCleanupReceiveHistory(std::shared_ptr<const Impl>);
    std::shared_ptr<const Impl> impl_;
};
} // namespace chast
