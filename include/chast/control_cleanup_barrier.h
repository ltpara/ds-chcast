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

// Immutable reconstruction of an original lifetime barrier. It exposes only
// the canonical member registrations and an already durable original proof;
// it never creates a live barrier or grants native cleanup authority.
class ControlCleanupBarrierHistory {
    struct Impl;
    std::shared_ptr<const Impl> impl_;
    explicit ControlCleanupBarrierHistory(std::shared_ptr<const Impl>);
public:
    static std::shared_ptr<const ControlCleanupBarrierHistory> read(
        const std::shared_ptr<const ControlCleanupJournalHistory>&, const std::string& session,
        uint64_t resource, std::string*);
    ControlCleanupBarrierHistory(const ControlCleanupBarrierHistory&) = delete;
    ControlCleanupBarrierHistory& operator=(const ControlCleanupBarrierHistory&) = delete;
    const ControlCleanupResourceHistory& original() const;
    const CleanupBarrierRef& reference() const;
    uint64_t generation() const;
    ControlCleanupResourceKind kind() const;
    const std::vector<CleanupBarrierMember>& members() const;
    bool registrations_complete() const;
    const std::vector<uint8_t>& terminal() const;
    const std::vector<uint8_t>& evidence() const;
};
bool valid_cleanup_barrier_ref(const CleanupBarrierRef&);
} // namespace chast
