#pragma once
#include "chast/control_cleanup_receive_history.h"
#include "chast/file_receive_resume.h"

namespace chast {
// Reconstructs evidence from a new receive owner and its exact predecessor at
// one complete journal chain point. It never opens a file, observes process
// exit, grants authority, truncates a suffix or retires the original tree.
class ControlCleanupReceiveResumeHistory {
    friend class ControlCleanupReceiveRecoveryClaim;
    friend class ControlCleanupReceiveVerification;
    friend class ControlCleanupJournal;
    bool preserved_for_claim(const ControlCleanupJournal&, const std::string& original_fence, const std::string& participant_fence) const;
    const std::vector<uint8_t>& claim_preparation() const;
    std::vector<uint8_t> evidence_at(uint64_t, const std::array<uint8_t, 32>&) const;
    static std::shared_ptr<const ControlCleanupReceiveResumeHistory> read_generation(
        const std::shared_ptr<ControlCleanupJournal>&, const std::string&, uint64_t,
        const std::shared_ptr<const ControlCleanupReceiveResumeHistory>& source, std::string*);
    struct Impl;
    std::shared_ptr<const Impl> impl_;
    explicit ControlCleanupReceiveResumeHistory(std::shared_ptr<const Impl>);
public:
    static std::shared_ptr<const ControlCleanupReceiveResumeHistory> read(
        const std::shared_ptr<ControlCleanupJournal>&, const std::string& resumed_session,
        uint64_t ordinal, std::string* error);
    ControlCleanupReceiveResumeHistory(const ControlCleanupReceiveResumeHistory&) = delete;
    ControlCleanupReceiveResumeHistory& operator=(const ControlCleanupReceiveResumeHistory&) = delete;
    const ControlCleanupContext& context() const;
    const ControlCleanupReceiveHistory& original() const;
    const std::shared_ptr<const ControlCleanupReceiveHistory>& original_history() const;
    const FileReceiveOfferBinding& offer() const;
    const FileReceiveResumeCheckpoint& checkpoint() const;
    uint64_t acknowledged_checkpoints() const;
    // Count refers only to this resumed owner; checkpoint ordinals continue
    // from the original receiver. ordinal=0 selects the latest acknowledgment.
    bool unresolved_effects() const;
    bool suffix_observed() const;
    bool final_digest_observed() const;
    bool publication_attempted() const;
    bool native_publication_observed() const;
    bool publication_confirmed() const;
    bool participant_ended() const;
    uint64_t chain_sequence() const;
    const std::array<uint8_t, 32>& chain_head() const;
    bool current(const ControlCleanupJournal&) const;
    bool available_for_restart() const;
    bool latest_checkpoint() const;
    const std::vector<uint8_t>& evidence() const;
};
} // namespace chast
