#pragma once

#include "chast/directory_owner.h"

namespace chast {
class ControlCleanupFileAccessScopeJournal;
// Includes the original barrier envelope and its bounded call observation.
inline constexpr size_t kFileAccessExitEvidenceLimit = 16384;
enum class FileAccessApi : uint8_t { OpenProcess = 1, Duplicate, Statistics, User, Session, Close, ReleaseSource, Revalidate, Borrow, ReturnBorrow };
struct FileAccessIdentity {
    uint64_t token = 0, authentication = 0, modified = 0;
    int64_t expires = 0;
    uint32_t type = 0, impersonation = 0, groups = 0, privileges = 0, session = UINT32_MAX;
    std::string sid;
    bool operator==(const FileAccessIdentity&) const = default;
};
struct FileAccessPreparation {
    std::string object;
    DirectoryProcess process;
    uint64_t source = 0;
    bool supplied = false;
    bool operator==(const FileAccessPreparation&) const = default;
};
struct FileAccessBorrowBinding {
    std::string object, owner;
    CleanupBarrierRef call;
    uint64_t handle = 0;
    FileAccessIdentity identity;
    bool operator==(const FileAccessBorrowBinding&) const = default;
};
// Keeps the original token alive until this original call's durable exit.
// This lease exposes no token-use or thread-impersonation authority.
class IOriginalFileAccessBorrow {
public:
    virtual ~IOriginalFileAccessBorrow() = default;
    virtual const FileAccessBorrowBinding& binding() const = 0;
    virtual bool ready() const = 0;
    virtual bool released() const = 0;
    virtual bool finish(std::string*) = 0;
    virtual bool attach_scope(const std::shared_ptr<ControlCleanupFileAccessScopeJournal>&) { return false; }
};
struct FileAccessBorrowObserver {
    CleanupBarrierRef call;
    std::function<std::vector<uint8_t>()> exit_evidence;
};
struct FileAccessIntent {
    std::string object;
    uint64_t sequence = 0, handle = 0;
    FileAccessApi api = FileAccessApi::OpenProcess;
    bool cleanup = false;
    std::optional<FileAccessBorrowBinding> borrow;
};
struct FileAccessResult {
    uint64_t sequence = 0, handle = 0;
    FileAccessApi api = FileAccessApi::OpenProcess;
    uint8_t executed = 0;
    std::array<uint32_t, 3> values{}, errors{};
    uint32_t required = 0, returned = 0;
    FileAccessIdentity identity;
    std::optional<FileAccessBorrowBinding> borrow;
    std::vector<uint8_t> exit_evidence;
    bool operator==(const FileAccessResult&) const = default;
};
struct FileAccessCleanupStatus {
    std::string object, error;
    FileAccessIdentity identity;
    uint64_t sequence = 0, handle = 0;
    bool observed = false, ordinary_closed = false, calling = false, effects_known = false;
    bool open_known = true, opened = false, statistics_known = false, user_known = false, session_known = false;
    bool initialized = false, token_closed = true, source_released = true;
    uint64_t borrows = 0;
    bool complete() const { return observed && ordinary_closed && !calling && effects_known && open_known && token_closed && source_released && !borrows && error.empty(); }
};
class IObservedFileAccess {
public:
    virtual ~IObservedFileAccess() = default;
    virtual bool ready() const = 0;
    virtual bool owns_borrow(const std::shared_ptr<IOriginalFileAccessBorrow>&) const { return false; }
    virtual std::shared_ptr<IOriginalFileAccessBorrow> borrow_call(FileAccessBorrowObserver, std::string* error) {
        if (error) *error = "access backend has no original call borrow capability"; return {};
    }
    virtual void close_admission() = 0;
    virtual FileAccessCleanupStatus status() const = 0;
    virtual FileAccessCleanupStatus cleanup() = 0;
};
enum class FileAccessRecovery { Blocked, NoPreparation, Retiring };
struct FileAccessObserver {
    std::string object;
    std::function<bool(std::shared_ptr<IObservedFileAccess>)> retain_original;
    std::function<bool(const FileAccessPreparation&)> prepare_owner;
    std::function<bool(const FileAccessIntent&)> prepare, not_submitted;
    std::function<bool(const FileAccessResult&)> complete;
    std::function<FileAccessRecovery(uint64_t)> recover_cleanup;
};
using FileAccessApiProvider = std::function<std::optional<FileAccessResult>(const FileAccessIntent&)>;
bool valid_file_access_identity(const FileAccessIdentity&);
// A supplied token is retained as an original reference and duplicated with
// SAME_ACCESS, never requesting additional rights. No token opens only the
// original process token with TOKEN_QUERY. This component observes ownership;
// using the token for impersonation still requires an original scope/borrow.
std::shared_ptr<IObservedFileAccess> create_observed_file_access(std::shared_ptr<void> source,
    FileAccessObserver, std::string*, FileAccessApiProvider = {});
} // namespace chast
