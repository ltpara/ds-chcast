#pragma once
#include "chast/control_cleanup_recovery_lineage.h"
#include "chast/wallpaper.h"
#include <mutex>
#include <set>
#include <map>

namespace chast {
class HostSecurity;
class ControlCleanupFileAdjudication;
class ControlCleanupFileSourceRecovery;
class ControlCleanupFileTreeRecovery;
class ControlCleanupCoordinator;
struct ControlCleanupAdjudicationRequest {
    std::shared_ptr<ControlCleanupJournal> journal;
    std::shared_ptr<const ControlCleanupRecoveryProducerSet> producers;
    ControlCleanupContext owner;
};
// Current signed-role/local admission for final disposition of a complete
// transaction. Does not authorize any resource API by itself. Each native
// backend still needs its independent identity check and durable Intent.
class ControlCleanupAdjudicationGrant {
    friend class HostSecurity;
    friend class ControlCleanupJournal;
    friend class ControlCleanupAdjudicationClaim;
    std::shared_ptr<const void> security_owner_;
    ControlCleanupAdjudicationRequest request_;
    std::vector<uint8_t> ticket_, proof_;
    std::string ticket_id_, ticket_key_;
    int64_t expires_ = 0;
    uint32_t permissions_ = 0, policy_version_ = 0;
    ControlCleanupAdjudicationGrant() = default;
public:
    ControlCleanupAdjudicationGrant(const ControlCleanupAdjudicationGrant&) = delete;
    ControlCleanupAdjudicationGrant& operator=(const ControlCleanupAdjudicationGrant&) = delete;
    const ControlCleanupContext& owner() const { return request_.owner; }
    const ControlCleanupRecoveryLineage& lineage() const { return *request_.producers->lineage(); }
    const std::vector<uint8_t>& evidence() const { return proof_; }
    int64_t expires_at() const { return expires_; }
};
// One acknowledged frame fences every original/participant session at the
// complete source chain point. A lost publication ACK yields no claim object;
// replay retains the fence and cannot adopt this process-local capability.
class ControlCleanupAdjudicationClaim {
    friend class ControlCleanupJournal;
    friend class ControlCleanupFileAdjudication;
    std::shared_ptr<ControlCleanupJournal> journal_;
    std::shared_ptr<const ControlCleanupAdjudicationGrant> grant_;
    std::shared_ptr<const void> journal_owner_;
    std::vector<uint8_t> proof_;
    std::mutex resources_mutex_;
    uint64_t next_resource_ = 65;
    std::set<std::pair<std::string, uint64_t>> files_;
    std::set<std::pair<std::string, uint64_t>> wallpaper_baselines_;
    std::set<std::pair<std::string, uint64_t>> wallpaper_baselines_in_progress_;
    // Only actual adjudication owners can publish an independently resolved
    // and closed child here. Original API evidence remains immutable.
    struct ResolvedResource {
        std::string participant_session;
        uint64_t participant_resource = 0;
        std::string binding_session;
        uint64_t binding_resource = 0;
        uint8_t role = 0;
        std::vector<uint8_t> proof;
        bool operator==(const ResolvedResource&) const = default;
    };
    std::map<std::pair<std::string, uint64_t>, ResolvedResource> resolved_resources_;
    bool record_resolved_resource(const std::string& source_session, uint64_t source_resource,
        uint64_t participant_resource, const std::string& binding_session, uint64_t binding_resource,
        uint8_t role, std::string* error);
    bool record_exit_only_resources(std::string* error);
    friend class ControlCleanupFileAdjudication;
    friend class ControlCleanupFileSourceRecovery;
    friend class ControlCleanupFileTreeRecovery;
    friend class ControlCleanupCoordinator;
    ControlCleanupAdjudicationClaim() = default;
public:
    static constexpr uint64_t resource_id = 64;
    ControlCleanupAdjudicationClaim(const ControlCleanupAdjudicationClaim&) = delete;
    ControlCleanupAdjudicationClaim& operator=(const ControlCleanupAdjudicationClaim&) = delete;
    bool current(HostSecurity&, int64_t now, std::string*) const;
    // Recover only a departed CWL1 baseline whose entire original API history
    // is known. Providers are injectable so tests never call the real desktop API.
    bool recover_wallpaper_baselines(HostSecurity&, int64_t now,
        WallpaperApiProvider, WallpaperDesktopProvider, std::string*);
    // Atomically closes a whole adjudicated lineage only when every source
    // effect has a terminal owner proof. Unknown effects and unresolved
    // participants keep the fence in place.
    bool finalize(HostSecurity&, int64_t now, std::string*);
    const ControlCleanupContext& owner() const { return grant_->owner(); }
    const ControlCleanupRecoveryLineage& lineage() const { return grant_->lineage(); }
    const std::shared_ptr<const ControlCleanupRecoveryLineage>& lineage_handle() const { return grant_->request_.producers->lineage(); }
    const ControlCleanupRecoveryProducerSet& producer_observation() const { return *grant_->request_.producers; }
    const std::shared_ptr<ControlCleanupJournal>& journal() const { return journal_; }
    const std::vector<uint8_t>& evidence() const { return proof_; }
    // Stable IDs for participant records created by a recovered worker. The
    // source key and role are durable inputs; the value is never a native
    // HANDLE and is safe to recompute after the worker is restarted.
    static uint64_t participant_resource_id(const std::string& source_session,
        uint64_t source_resource, uint8_t role);
};
}
