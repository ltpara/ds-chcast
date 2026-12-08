#pragma once

#include "chast/control_cleanup_file_adjudication.h"

namespace chast {

// Recovers the compound CFO6 reader/token/scope/restore/lifetime obligation
// after its original producer has exited. A confirmed source group receives
// an independently bound terminal proof. Unknown source effects are recorded
// as Abandoned in the successor participant and keep the recovery incomplete;
// the coordinator never replays a source Read or adopts an old HANDLE.
struct ControlCleanupFileSourceRecoveryStatus {
    size_t sources = 0;
    size_t inspected = 0;
    size_t resolved = 0;
    size_t cleaned = 0;
    size_t unknown = 0;
    size_t pending = 0;
    size_t blocked = 0;
    bool source_current = false;
    bool complete = false;
    std::vector<uint64_t> pending_resources;
    std::string error;
};

class ControlCleanupFileSourceRecovery : public std::enable_shared_from_this<ControlCleanupFileSourceRecovery> {
    struct Impl;
    std::unique_ptr<Impl> impl_;
    explicit ControlCleanupFileSourceRecovery(std::unique_ptr<Impl>);
public:
    static std::shared_ptr<ControlCleanupFileSourceRecovery> allocate(
        std::shared_ptr<ControlCleanupAdjudicationClaim>, std::shared_ptr<HostSecurity>,
        std::function<int64_t()> clock, std::string*);
    ~ControlCleanupFileSourceRecovery();
    ControlCleanupFileSourceRecovery(const ControlCleanupFileSourceRecovery&) = delete;
    ControlCleanupFileSourceRecovery& operator=(const ControlCleanupFileSourceRecovery&) = delete;

    bool reconcile(std::string*);
    ControlCleanupFileSourceRecoveryStatus status() const;
};

} // namespace chast
