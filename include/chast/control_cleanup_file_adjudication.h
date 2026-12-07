#pragma once
#include "chast/control_cleanup_adjudication.h"
#include "chast/control_cleanup_file_history.h"

namespace chast {
enum class ControlCleanupFileNamespace : uint8_t { Unknown, Absent, Temporary, Published, Replaced, Ambiguous };
struct ControlCleanupFileAdjudicationStatus {
    ControlCleanupFileNamespace state = ControlCleanupFileNamespace::Unknown;
    bool inspected = false, resolved = false, calling = false, pending = false, cleaned = false;
    bool delete_accepted = false;
    std::wstring matched_name;
    FileObjectIdentity observed;
    std::string error;
};
// Actual new owner: pins the entire old parent identity chain, opens only
// recorded names relative to its own parent HANDLE and independently queries
// identity/name. Never creates, writes, truncates or replays Rename. Native
// disposition has a separate new Intent and exact API result; old source
// records are untouched. Cleanup closes this owner's handles independently.
class ControlCleanupFileAdjudication : public std::enable_shared_from_this<ControlCleanupFileAdjudication> {
    struct Impl;
    std::unique_ptr<Impl> impl_;
    explicit ControlCleanupFileAdjudication(std::unique_ptr<Impl>);
public:
    static std::shared_ptr<ControlCleanupFileAdjudication> allocate(
        std::shared_ptr<ControlCleanupAdjudicationClaim>, std::shared_ptr<HostSecurity>,
        std::shared_ptr<const ControlCleanupFileHistory>, std::function<int64_t()> clock, std::string*,
        uint64_t durable_resource = 0, std::vector<uint8_t> inherited_terminal = {});
    ~ControlCleanupFileAdjudication();
    ControlCleanupFileAdjudication(const ControlCleanupFileAdjudication&) = delete;
    ControlCleanupFileAdjudication& operator=(const ControlCleanupFileAdjudication&) = delete;
    bool inspect(std::string*);
    bool dispose(std::string*);
    bool cleanup(std::string*);
    ControlCleanupFileAdjudicationStatus status() const;
    uint64_t resource_id() const;
    const std::vector<uint8_t>& evidence() const;
};
}
