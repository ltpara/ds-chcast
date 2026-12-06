#pragma once
#include "chast/control_cleanup_receive_history.h"
#include "chast/control_cleanup_producer_exit.h"
#include "chast/control_cleanup_receive_resume_history.h"
#include <atomic>

namespace chast {
class HostSecurity;
struct ControlCleanupReceiveRecoveryRequest {
    std::shared_ptr<ControlCleanupJournal> journal;
    std::shared_ptr<const ControlCleanupReceiveHistory> history;
    std::shared_ptr<const ControlCleanupProducerExit> exited;
    ControlCleanupContext owner;
    FileReceiveOfferBinding offer;
    // Optional later generation. These are immutable actual-reader/exit
    // objects, never serialized grants or a caller's recovery-success flag.
    std::shared_ptr<const ControlCleanupReceiveResumeHistory> resumed;
    std::shared_ptr<const ControlCleanupProducerExit> original_exited;
};
// Minted only after HostSecurity evaluates a fresh signed v2 ticket, its
// possession proof, current role policy and local unattended admission.
// This grants recovery verification only. Resume writing/truncation needs a
// later durable claim and independent current file/prefix verification.
class ControlCleanupReceiveRecoveryGrant {
    friend class ControlCleanupReceiveRecoveryClaim;
    friend class HostSecurity;
    friend class ControlCleanupJournal;
    friend class ControlCleanupReceiveResumeClaim;
    friend class ControlCleanupReceiveVerification;
    std::shared_ptr<const void> security_owner_;
    ControlCleanupReceiveRecoveryRequest request_;
    std::vector<uint8_t> ticket_, proof_;
    std::string ticket_id_, ticket_key_;
    int64_t expires_ = 0;
    uint32_t permissions_ = 0, policy_version_ = 0;
    ControlCleanupReceiveRecoveryGrant() = default;
public:
    ControlCleanupReceiveRecoveryGrant(const ControlCleanupReceiveRecoveryGrant&) = delete;
    ControlCleanupReceiveRecoveryGrant& operator=(const ControlCleanupReceiveRecoveryGrant&) = delete;
    const ControlCleanupContext& owner() const { return request_.owner; }
    const FileReceiveOfferBinding& offer() const { return request_.offer; }
    const ControlCleanupReceiveHistory& history() const { return *request_.history; }
    const ControlCleanupProducerExit& producer_exit() const { return *request_.exited; }
    const std::string& ticket_id() const { return ticket_id_; }
    int64_t expires_at() const { return expires_; }
    const std::vector<uint8_t>& evidence() const { return proof_; }
    bool restarted() const { return bool(request_.resumed); }
    uint64_t checkpoint_offset() const { return request_.resumed ? request_.resumed->checkpoint().offset : history().checkpoint().offset; }
    uint64_t checkpoint_ordinal() const { return request_.resumed ? request_.resumed->checkpoint().ordinal : history().checkpoint().ordinal; }
    const std::array<uint8_t, 32>& checkpoint_digest() const { return request_.resumed ? request_.resumed->checkpoint().prefix_digest : history().checkpoint().prefix_digest; }
};
// A successful durable claim is independent of the original cleanup owner.
// A published but unacknowledged claim remains fenced and grants no native
// authority. Currentness preserves the exact original resource snapshots
// while permitting this claimant's own separately journaled operations.
class ControlCleanupReceiveRecoveryClaim {
    friend class ControlCleanupJournal;
    friend class ControlCleanupReceiveVerification;
    friend class HostSecurity;
    std::shared_ptr<ControlCleanupJournal> journal_;
    std::shared_ptr<const ControlCleanupReceiveRecoveryGrant> grant_;
    std::shared_ptr<const void> journal_owner_;
    std::vector<uint8_t> proof_;
    std::atomic<bool> verification_allocated_{false};
    ControlCleanupReceiveRecoveryClaim() = default;
public:
    ControlCleanupReceiveRecoveryClaim(const ControlCleanupReceiveRecoveryClaim&) = delete;
    ControlCleanupReceiveRecoveryClaim& operator=(const ControlCleanupReceiveRecoveryClaim&) = delete;
    static constexpr uint64_t resource_id = 64;
    bool current(HostSecurity&, int64_t now, std::string*) const;
    const ControlCleanupContext& owner() const { return grant_->owner(); }
    const ControlCleanupReceiveHistory& history() const { return grant_->history(); }
    const FileReceiveOfferBinding& offer() const { return grant_->offer(); }
    const std::shared_ptr<ControlCleanupJournal>& journal() const { return journal_; }
    const std::vector<uint8_t>& evidence() const { return proof_; }
    bool restarted() const { return grant_->restarted(); }
    uint64_t checkpoint_offset() const { return grant_->checkpoint_offset(); }
    uint64_t checkpoint_ordinal() const { return grant_->checkpoint_ordinal(); }
    const std::array<uint8_t, 32>& checkpoint_digest() const { return grant_->checkpoint_digest(); }
};
} // namespace chast
