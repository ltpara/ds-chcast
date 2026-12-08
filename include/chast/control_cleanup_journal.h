#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace chast {
class HostSecurity;
class ControlCleanupReceiveRecoveryGrant;
class ControlCleanupReceiveRecoveryClaim;
class ControlCleanupReceiveResumeGrant;
class ControlCleanupReceiveResumeClaim;
class ControlCleanupAdjudicationGrant;
class ControlCleanupAdjudicationClaim;

// This is an elevated, machine-store primitive. A restricted tray must use a
// provisioned broker; putting the journal beside a writable policy JSON does
// not satisfy this contract. Opening never creates or migrates the root.
struct ControlCleanupStoreIdentity {
    std::string host_id;
    std::string host_fingerprint; // canonical lowercase SHA-256, 64 hex digits
    std::string owner_sid;        // original process token user SID; no logon LUID
    bool operator==(const ControlCleanupStoreIdentity&) const = default;
};

struct ControlCleanupContext {
    ControlCleanupStoreIdentity store;
    std::string runtime_id; // 128-bit random ids, 32 lowercase hex digits
    std::string session_id;
    uint64_t connection_id = 0;
    std::string subject;
    std::array<uint8_t, 32> revision{};
    uint64_t policy_serial = 0; // verified ControlPolicyGuard value, not JSON
    uint32_t os_session_id = 0;
    uint32_t process_id = 0;
    uint64_t process_created = 0; // GetProcessTimes FILETIME; no PID-only match
    bool operator==(const ControlCleanupContext&) const = default;
};

enum class ControlCleanupResourceKind : uint8_t {
    Input = 1, BlockInput, Clipboard, ClipboardStaging, Transport, Media,
    FileReceive, FileSource, Recording, Elevation, Display, Wallpaper, Power,
};
enum class ControlCleanupDisposition : uint8_t { Open = 1, Retiring, Verified, Abandoned };

struct ControlCleanupResource {
    uint64_t id = 0;
    ControlCleanupResourceKind kind = ControlCleanupResourceKind::Input;
    ControlCleanupDisposition disposition = ControlCleanupDisposition::Open;
    bool effect_pending = false;
    bool effect_not_submitted = false;
    uint64_t effect_sequence = 0;
    // Reserved records are consumed only by retirement cleanup, never by
    // ordinary effects. They are replayed and released at a terminal outcome.
    size_t cleanup_records_remaining = 0;
    std::vector<uint8_t> prepared;
    std::vector<uint8_t> effect_intent;
    std::vector<uint8_t> effect_result;
    std::vector<uint8_t> retirement_evidence;
    // Permanent original-transaction fence, including a claim whose final
    // publication was not acknowledged. It never proves original cleanup.
    std::string recovery_session;
    bool operator==(const ControlCleanupResource&) const = default;
};
struct ControlCleanupSession {
    ControlCleanupContext context;
    bool ended = false;
    std::vector<ControlCleanupResource> resources;
    // Reconstructed only from original claim frames. Whole-transaction
    // adjudication fences sessions without changing original API outcomes.
    std::string recovery_root;
    std::string adjudication_session;
    // Abandonment is an audited outcome, never a successful cleanup result.
    bool verified() const;
    bool outstanding() const;
};

enum class ControlCleanupWritePoint { Staged, Written, Flushed, Published, LockStaged, LockPublished };
// CCJ1's opcodes. Begin/End and the new session's ReceiveRecoveryClaim in a
// resource history refer to its containing session; other records refer to
// that exact resource only. Older readers fail closed on the new opcode.
enum class ControlCleanupRecordKind : uint8_t {
    Begin = 1, Prepare, Intent, Result, Retire, Verify, Abandon, End,
    PrepareCleanup, ReserveCleanup, CleanupIntent, NotSubmitted, ReceiveRecoveryClaim, ReceiveResumeClaim, ReceiveRestartClaim, AdjudicationClaim,
    AdjudicationFinalize,
};
// Copied only from a fully replayed claim frame. This is read-only evidence;
// it cannot construct a recovery grant or a native file owner.
struct ControlCleanupClaimRecord {
    ControlCleanupContext owner;
    std::string original_session, predecessor;
    uint64_t original_file = 0, original_sidecar = 0, claim_resource = 0, expected_sequence = 0;
    std::array<uint8_t, 32> expected_head{};
    std::vector<uint8_t> predecessor_terminal;
    std::vector<uint8_t> predecessor_preparation;
    std::vector<std::string> source_sessions; // AdjudicationClaim: complete, sorted scope
};
struct ControlCleanupRecord {
    uint64_t sequence = 0, resource = 0, effect_sequence = 0, cleanup_records = 0;
    ControlCleanupRecordKind kind{};
    ControlCleanupResourceKind resource_kind{}; // Prepare/PrepareCleanup only
    std::vector<uint8_t> data;
    std::array<uint8_t, 32> previous{}, digest{};
    std::optional<ControlCleanupClaimRecord> claim;
};
class ControlCleanupResourceHistory {
    friend class ControlCleanupJournal;
    friend class ControlCleanupJournalHistory;
    std::shared_ptr<const void> owner_;
    ControlCleanupSession session_;
    uint64_t resource_ = 0, sequence_ = 0;
    std::array<uint8_t, 32> head_{};
    std::vector<ControlCleanupRecord> records_;
    ControlCleanupResourceHistory(std::shared_ptr<const void> owner, ControlCleanupSession session,
        uint64_t resource, uint64_t sequence, std::array<uint8_t, 32> head,
        std::vector<ControlCleanupRecord> records);
public:
    ControlCleanupResourceHistory(const ControlCleanupResourceHistory&) = delete;
    ControlCleanupResourceHistory& operator=(const ControlCleanupResourceHistory&) = delete;
    const ControlCleanupContext& context() const { return session_.context; }
    const ControlCleanupResource& resource() const { return session_.resources.front(); }
    bool session_ended() const { return session_.ended; }
    uint64_t resource_id() const { return resource_; }
    uint64_t sequence() const { return sequence_; } // entire validated chain
    const std::array<uint8_t, 32>& head() const { return head_; }
    const std::vector<ControlCleanupRecord>& records() const { return records_; }
};

enum class ControlCleanupStorePoint { Open, Commit, Reconcile, Close, History };
// Exact validated frame bytes, including Begin and claim contexts. The
// session is the containing owner (a claim's new owner), not its source.
// Public record copies do not carry the snapshot's private writer seal.
struct ControlCleanupJournalRecord {
    std::string session;
    ControlCleanupRecord operation;
    std::vector<uint8_t> frame;
};
class ControlCleanupJournalHistory {
    friend class ControlCleanupJournal;
    std::shared_ptr<const void> owner_;
    ControlCleanupStoreIdentity store_;
    std::vector<ControlCleanupSession> sessions_;
    std::vector<ControlCleanupJournalRecord> records_;
    uint64_t sequence_ = 0;
    size_t frame_bytes_ = 0;
    std::array<uint8_t, 32> head_{};
    ControlCleanupJournalHistory(std::shared_ptr<const void>, ControlCleanupStoreIdentity,
        std::vector<ControlCleanupSession>, std::vector<ControlCleanupJournalRecord>,
        uint64_t, std::array<uint8_t, 32>, size_t);
public:
    ControlCleanupJournalHistory(const ControlCleanupJournalHistory&) = delete;
    ControlCleanupJournalHistory& operator=(const ControlCleanupJournalHistory&) = delete;
    const ControlCleanupStoreIdentity& store() const { return store_; }
    const std::vector<ControlCleanupSession>& sessions() const { return sessions_; }
    const std::vector<ControlCleanupJournalRecord>& records() const { return records_; }
    uint64_t sequence() const { return sequence_; }
    const std::array<uint8_t, 32>& head() const { return head_; }
    size_t frame_bytes() const { return frame_bytes_; }
    // Derive one immutable resource view from these already validated exact
    // frames; no second disk read and no change to this snapshot's seal/point.
    std::shared_ptr<const ControlCleanupResourceHistory> resource_history(
        const std::string& session, uint64_t resource, std::string* error) const;
};
struct ControlCleanupJournalOptions {
    size_t max_records = 65536;
    size_t max_sessions = 1024;
    size_t max_resources = 4096;
    // Isolated fault seam, called on the writer thread; production leaves it
    // empty. A failed post-publication checkpoint poisons this handle, so a
    // retry must first reconcile the published record under the retained lock
    // or reopen after the original writer has closed.
    std::function<bool(ControlCleanupWritePoint)> write_checkpoint;
    // Isolated read-only trace seam on the original process writer. It cannot
    // replace identity checks or perform a store operation on a caller thread.
    // Snapshots are allowed; synchronous mutation/replay is rejected. Callbacks
    // must not destroy their journal or wait for a caller that is awaiting I/O.
    std::function<void(ControlCleanupStorePoint)> store_observer;
};

class ControlCleanupJournal {
public:
    static std::unique_ptr<ControlCleanupJournal> open(const std::wstring& root,
        const ControlCleanupStoreIdentity& expected, std::string* error,
        ControlCleanupJournalOptions options = {});
    ~ControlCleanupJournal();
    ControlCleanupJournal(const ControlCleanupJournal&) = delete;
    ControlCleanupJournal& operator=(const ControlCleanupJournal&) = delete;

    bool begin(const ControlCleanupContext&, std::string* error);
    bool prepare(const std::string& session, uint64_t resource,
        ControlCleanupResourceKind kind, const std::vector<uint8_t>& data, std::string* error);
    bool prepare_with_cleanup(const std::string& session, uint64_t resource,
        ControlCleanupResourceKind kind, const std::vector<uint8_t>& data,
        size_t cleanup_records, std::string* error);
    bool reserve_cleanup(const std::string& session, uint64_t resource,
        size_t cleanup_records, std::string* error);
    bool cleanup_intent(const std::string& session, uint64_t resource, uint64_t sequence,
        const std::vector<uint8_t>& canonical_payload, std::string* error);
    // Original live owner evidence that prepare never authorized the API.
    // May resolve an identically published intent; never invents an API result.
    bool effect_not_submitted(const std::string& session, uint64_t resource, uint64_t sequence,
        const std::vector<uint8_t>& canonical_payload, std::string* error);
    bool effect_intent(const std::string& session, uint64_t resource, uint64_t sequence,
        const std::vector<uint8_t>& canonical_payload, std::string* error);
    bool effect_result(const std::string& session, uint64_t resource, uint64_t sequence,
        const std::vector<uint8_t>& canonical_result, std::string* error);
    bool retire(const std::string& session, uint64_t resource, std::string* error);
    // Evidence must come from the actual resource owner/backend. This store
    // preserves it; it does not authenticate arbitrary callers as a backend.
    bool verify(const std::string& session, uint64_t resource,
        const std::vector<uint8_t>& evidence, std::string* error);
    bool abandon(const std::string& session, uint64_t resource,
        const std::vector<uint8_t>& audit_evidence, std::string* error);
    bool end(const std::string& session, std::string* error);

    std::vector<ControlCleanupSession> sessions() const;
    uint64_t sequence() const;
    std::array<uint8_t, 32> head() const;
    bool requires_reopen() const;
    // Validate the complete chain under this original writer's retained lock,
    // returning all records of one exact resource plus its Begin/End. A byte
    // budget refuses the whole result, never a partial list. This sealed
    // history grants no native API/recovery authority. Currentness refers to
    // this handle and chain point, not a promise about future operations.
    std::shared_ptr<const ControlCleanupResourceHistory> resource_history(const std::string& session,
        uint64_t resource, std::string* error, size_t max_payload_bytes = 128ull * 1024 * 1024);
    bool history_current(const ControlCleanupResourceHistory&) const;
    // One original writer read returns every session/resource and every exact
    // source frame at a single acknowledged chain point. A whole-frame byte
    // budget refuses the entire snapshot; it never returns a partial tree.
    // Source evidence does not certify cleanup or grant native authority.
    std::shared_ptr<const ControlCleanupJournalHistory> store_history(std::string* error,
        size_t max_frame_bytes = 128ull * 1024 * 1024);
    bool history_current(const ControlCleanupJournalHistory&) const;
    bool history_preserved(const ControlCleanupResourceHistory&, const std::string& recovery_session) const;
    // Exact immutable comparison across a typed claim's fence transfer. This
    // only judges evidence; it does not change a fence or admit an operation.
    bool history_fenced(const ControlCleanupResourceHistory&, const std::string& before, const std::string& after) const;
    // One atomic frame creates the recovery session/resource and fences all
    // three original resources at their sealed chain point. No native work
    // is authorized on an uncertain return; reconciliation cannot mint a
    // replacement claim or adopt another process's handles.
    std::shared_ptr<ControlCleanupReceiveRecoveryClaim> claim_receive_recovery(HostSecurity&,
        const std::shared_ptr<const ControlCleanupReceiveRecoveryGrant>&, int64_t now, std::string*);
    std::shared_ptr<ControlCleanupReceiveResumeClaim> claim_receive_resume(HostSecurity&,
        const std::shared_ptr<const ControlCleanupReceiveResumeGrant>&, int64_t now, std::string*);
    std::shared_ptr<ControlCleanupAdjudicationClaim> claim_adjudication(HostSecurity&,
        const std::shared_ptr<const ControlCleanupAdjudicationGrant>&, int64_t now, std::string*);
    // Writes/replay/open/close run on one retained original process thread,
    // independently of any file-access impersonation on a calling thread.
    // Read-only snapshots stay available while its disk operation is in flight.
    // Replay while retaining the existing exclusive writer lock and directory
    // anchors. A partial/foreign final record remains an error; no repair or
    // truncation is performed. Used after uncertain publication by its owner.
    bool reconcile(std::string* error);
    // No truncation/compaction API: even completed records remain durable
    // until the later authenticated agent/server acknowledgment protocol.
private:
    friend class ControlCleanupReceiveRecoveryClaim;
    friend class ControlCleanupReceiveResumeClaim;
    friend class ControlCleanupAdjudicationClaim;
    bool adjudication_claim_current(const ControlCleanupAdjudicationClaim&) const;
    bool finalize_adjudication_claim(ControlCleanupAdjudicationClaim&, HostSecurity&, int64_t, std::string*);
    bool receive_claim_current(const ControlCleanupReceiveRecoveryClaim&) const;
    bool receive_resume_claim_current(const ControlCleanupReceiveResumeClaim&) const;
    struct Impl;
    explicit ControlCleanupJournal(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};

// Gets the real process owner SID, OS session and process creation time.
// AuthenticationId is deliberately not used to compare split UAC tokens.
bool capture_control_cleanup_process(ControlCleanupContext&, std::string* error);
// 16 random bytes encoded as 32 lowercase hex characters. Display/password
// tokens have a different alphabet and must not be used as durable IDs.
std::string generate_control_cleanup_id();

} // namespace chast
