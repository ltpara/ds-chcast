#pragma once

#include "chast/control_cleanup_journal.h"
#include "chast/directory_owner.h"

namespace chast {
enum class CleanupBarrierMemberKind : uint8_t { Directory = 1, File, Access, AccessScope, SourceReader };
struct CleanupBarrierMember {
    uint64_t resource = 0;
    std::string object;
    CleanupBarrierMemberKind kind = CleanupBarrierMemberKind::Directory;
    bool operator==(const CleanupBarrierMember&) const = default;
};
struct CleanupBarrierProof {
    bool observed = false, complete = false;
    std::vector<uint8_t> evidence;
};
// A logical lifetime barrier for one original file/staging generation. Its
// reader must retain the original receiver, reader and publication observations;
// a UI row or a replacement generation is not an observation of those calls.
class ControlCleanupBarrierJournal {
public:
    static std::shared_ptr<ControlCleanupBarrierJournal> allocate(std::shared_ptr<ControlCleanupJournal>,
        const ControlCleanupContext&, uint64_t resource, ControlCleanupResourceKind, uint64_t generation,
        std::function<CleanupBarrierProof()>, std::string*);
    ~ControlCleanupBarrierJournal();
    bool prepare(std::string*);
    bool register_original(CleanupBarrierMember, std::string*);
    bool ready_for(const CleanupBarrierMember&) const;
    bool belongs_to(const std::shared_ptr<ControlCleanupJournal>&, const ControlCleanupContext&, ControlCleanupResourceKind) const;
    // Stops membership before any final observation. Retry preserves the same
    // registration and final proof when durable acknowledgement is lost.
    void seal();
    bool poll(std::string*);
    bool verified() const;
    CleanupBarrierRef reference() const;
    std::vector<uint8_t> evidence() const;
private:
    struct Impl;
    explicit ControlCleanupBarrierJournal(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};
bool valid_cleanup_barrier_ref(const CleanupBarrierRef&);
} // namespace chast
