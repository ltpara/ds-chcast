#pragma once
#include "chast/control_cleanup_journal.h"
#include "chast/control_cleanup_producer_exit.h"

namespace chast {
// Read-only worker status for unfinished durable cleanup transactions. The
// counts describe the validated journal snapshot; readiness is only a signal
// that the later authorization/claim path may be attempted.
struct ControlCleanupRecoveryStatus {
    size_t retained_owners = 0;
    size_t pending_lineages = 0;
    size_t pending_sessions = 0;
    size_t pending_resources = 0;
    size_t pending_effects = 0;
    size_t abandoned_resources = 0;
    std::vector<std::string> pending_original_sessions;
    bool journal_available = false;
    bool scan_complete = false;
    bool producer_observation_complete = true;
    bool all_producers_exited = false;
    bool recovery_ready = false;
    bool has_unknown_effect = false;
    bool has_pid_reuse = false;
    std::string error;
};

// Complete source scope for one original transaction and every recovery
// participant. Includes all resource kinds and unknown effects, independent
// of checkpoint availability or CRQ2/CRQ3/CRQ5 binding completeness.
// It never classifies an original API as not-submitted or retires anything.
class ControlCleanupRecoveryLineage {
    struct Impl;
    std::shared_ptr<const Impl> impl_;
    explicit ControlCleanupRecoveryLineage(std::shared_ptr<const Impl>);
public:
    static std::shared_ptr<const ControlCleanupRecoveryLineage> read(
        std::shared_ptr<const ControlCleanupJournalHistory>, const std::string& original_session, std::string*);
    ControlCleanupRecoveryLineage(const ControlCleanupRecoveryLineage&) = delete;
    ControlCleanupRecoveryLineage& operator=(const ControlCleanupRecoveryLineage&) = delete;
    const std::shared_ptr<const ControlCleanupJournalHistory>& source() const;
    const ControlCleanupSession& original() const;
    // Pointers refer to the retained immutable source snapshot.
    const std::vector<const ControlCleanupSession*>& sessions() const;
    const std::vector<size_t>& source_records() const;
    size_t resource_count() const;
    size_t pending_effects() const;
    size_t abandoned_resources() const;
    bool all_sessions_verified() const;
    bool current(const ControlCleanupJournal&) const;
    const std::vector<uint8_t>& evidence() const;
};

// Actual exit observations for every scoped session, including participants
// whose original claim ACK was lost. This is the all-producers-exited recovery
// path; a still-live participant requires its separate actual owner protocol.
// Even a complete set is only evidence, not fresh role/native authority.
class ControlCleanupRecoveryProducerSet {
    std::shared_ptr<const ControlCleanupRecoveryLineage> lineage_;
    std::vector<std::shared_ptr<const ControlCleanupProducerExit>> exits_;
    std::vector<uint8_t> proof_;
    ControlCleanupRecoveryProducerSet() = default;
public:
    static std::shared_ptr<const ControlCleanupRecoveryProducerSet> observe(
        const std::shared_ptr<const ControlCleanupRecoveryLineage>&, std::string*);
    ControlCleanupRecoveryProducerSet(const ControlCleanupRecoveryProducerSet&) = delete;
    ControlCleanupRecoveryProducerSet& operator=(const ControlCleanupRecoveryProducerSet&) = delete;
    const std::shared_ptr<const ControlCleanupRecoveryLineage>& lineage() const { return lineage_; }
    const std::vector<std::shared_ptr<const ControlCleanupProducerExit>>& exits() const { return exits_; }
    bool current(const ControlCleanupJournal&) const;
    const std::vector<uint8_t>& evidence() const { return proof_; }
};
}
