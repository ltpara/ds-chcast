#pragma once
#include "chast/control_cleanup_receive_verification.h"
#include "chast/file_receive_resume.h"
#include <span>

namespace chast {
class ControlCleanupReceiveResume;
using ControlCleanupReceiveResumeCheckpoint = FileReceiveResumeCheckpoint;
// A fresh admission following a completed, independently cleaned verifier.
// It cannot be constructed from serialized CRF1 bytes or a caller boolean.
class ControlCleanupReceiveResumeGrant {
    friend class HostSecurity;
    friend class ControlCleanupJournal;
    friend class ControlCleanupReceiveResumeClaim;
    std::shared_ptr<const ControlCleanupReceiveRecoveryGrant> authority_;
    std::shared_ptr<const ControlCleanupReceiveVerification> verification_;
    uint64_t sequence_ = 0;
    std::array<uint8_t, 32> head_{};
    std::vector<uint8_t> proof_;
    ControlCleanupReceiveResumeGrant() = default;
public:
    ControlCleanupReceiveResumeGrant(const ControlCleanupReceiveResumeGrant&) = delete;
    ControlCleanupReceiveResumeGrant& operator=(const ControlCleanupReceiveResumeGrant&) = delete;
    const ControlCleanupContext& owner() const { return authority_->owner(); }
    const FileReceiveOfferBinding& offer() const { return authority_->offer(); }
    const ControlCleanupReceiveHistory& history() const { return authority_->history(); }
    const std::vector<uint8_t>& evidence() const { return proof_; }
    bool restarted() const { return authority_->restarted(); }
    uint64_t checkpoint_offset() const { return authority_->checkpoint_offset(); }
    uint64_t checkpoint_ordinal() const { return authority_->checkpoint_ordinal(); }
    const std::array<uint8_t, 32>& checkpoint_digest() const { return authority_->checkpoint_digest(); }
};
class ControlCleanupReceiveResumeClaim {
    friend class ControlCleanupJournal;
    friend class ControlCleanupReceiveResume;
    std::shared_ptr<const ControlCleanupReceiveResumeGrant> grant_;
    std::shared_ptr<ControlCleanupJournal> journal_;
    std::shared_ptr<const void> journal_owner_;
    std::vector<uint8_t> proof_;
    std::atomic<bool> allocated_{false};
    ControlCleanupReceiveResumeClaim() = default;
public:
    ControlCleanupReceiveResumeClaim(const ControlCleanupReceiveResumeClaim&) = delete;
    ControlCleanupReceiveResumeClaim& operator=(const ControlCleanupReceiveResumeClaim&) = delete;
    static constexpr uint64_t resource_id = 64;
    bool current(HostSecurity&, int64_t now, std::string*) const;
    const ControlCleanupContext& owner() const { return grant_->owner(); }
    const FileReceiveOfferBinding& offer() const { return grant_->offer(); }
    const ControlCleanupReceiveHistory& history() const { return grant_->history(); }
    const std::shared_ptr<ControlCleanupJournal>& journal() const { return journal_; }
    const std::vector<uint8_t>& evidence() const { return proof_; }
    bool restarted() const { return grant_->restarted(); }
    uint64_t checkpoint_offset() const { return grant_->checkpoint_offset(); }
    uint64_t checkpoint_ordinal() const { return grant_->checkpoint_ordinal(); }
    const std::array<uint8_t, 32>& checkpoint_digest() const { return grant_->checkpoint_digest(); }
};
// Owns new native handles and a freshly rebuilt hash. No old HANDLE/hash
// provider or serialized proof is adopted. A failed confirmation closes
// ordinary admission and retains this same instance for cleanup retry.
class ControlCleanupReceiveResume : public IResumedFileReceive, public std::enable_shared_from_this<ControlCleanupReceiveResume> {
    struct Impl;
    std::unique_ptr<Impl> impl_;
    explicit ControlCleanupReceiveResume(std::unique_ptr<Impl>);
public:
    static std::shared_ptr<ControlCleanupReceiveResume> allocate(
        const std::shared_ptr<ControlCleanupReceiveResumeClaim>&, const std::shared_ptr<HostSecurity>&,
        std::function<int64_t()> clock, std::string*);
    ~ControlCleanupReceiveResume();
    ControlCleanupReceiveResume(const ControlCleanupReceiveResume&) = delete;
    ControlCleanupReceiveResume& operator=(const ControlCleanupReceiveResume&) = delete;
    const ControlCleanupContext& context() const override;
    const FileReceiveOfferBinding& offer() const override;
    bool bind_receiver(const FileReceiveOfferBinding&, const std::filesystem::path&, std::function<bool()> cancelled, std::string*) override;
    bool start(std::string*) override;
    bool write(uint64_t offset, std::span<const uint8_t>, std::string*) override;
    bool checkpoint(ControlCleanupReceiveResumeCheckpoint&, std::string*) override;
    bool finish(std::string*) override;
    bool publish(std::string& final_path, std::string*) override;
    bool cleanup(std::string*) override;
    void close_admission() override;
    FileCleanupStatus cleanup_status() const override;
    bool ready() const;
    bool digest_verified() const;
    bool cleaned() const;
    uint64_t offset() const override;
    const std::vector<uint8_t>& evidence() const;
    bool published() const;
    const std::vector<uint8_t>& publication_evidence() const;
};
} // namespace chast
