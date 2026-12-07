#pragma once

#include "chast/control_cleanup_file_adjudication.h"
#include "chast/control_cleanup_barrier.h"

namespace chast {

// The status describes only the participant coordinator. A complete status
// means every discovered ClipboardStaging participant has its own durable
// terminal record; it does not imply that the original transaction was
// retired or that the whole adjudication claim can be ended.
struct ControlCleanupFileTreeRecoveryStatus {
    size_t participants = 0;
    size_t native_participants = 0;
    size_t logical_participants = 0;
    size_t borrow_participants = 0;
    size_t barrier_participants = 0;
    size_t inspected = 0;
    size_t resolved = 0;
    size_t cleaned = 0;
    size_t pending = 0;
    size_t blocked = 0;
    bool source_current = false;
    bool complete = false;
    std::vector<uint64_t> pending_resources;
    std::string error;
};

// Rebuilds the original ClipboardStaging tree from one sealed adjudication
// lineage. Native file/directory owners are independent durable participants;
// logical receive/barrier/borrow records are settled only after all native
// children have reached a terminal participant state. No original frame is
// rewritten and no old numeric HANDLE is adopted.
class ControlCleanupFileTreeRecovery : public std::enable_shared_from_this<ControlCleanupFileTreeRecovery> {
    struct Impl;
    std::unique_ptr<Impl> impl_;
    explicit ControlCleanupFileTreeRecovery(std::unique_ptr<Impl>);
public:
    static std::shared_ptr<ControlCleanupFileTreeRecovery> allocate(
        std::shared_ptr<ControlCleanupAdjudicationClaim>, std::shared_ptr<HostSecurity>,
        std::function<int64_t()> clock, std::string*);
    ~ControlCleanupFileTreeRecovery();
    ControlCleanupFileTreeRecovery(const ControlCleanupFileTreeRecovery&) = delete;
    ControlCleanupFileTreeRecovery& operator=(const ControlCleanupFileTreeRecovery&) = delete;

    bool reconcile(std::string*);
    ControlCleanupFileTreeRecoveryStatus status() const;
};
}
