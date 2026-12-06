#pragma once
#include "chast/file_access_owner.h"

namespace chast {
class ControlCleanupFileAccessScopeJournal;
namespace detail { class FileAccessScope; }
enum class FileAccessScopeMode : uint8_t { Process = 1, Impersonation };
struct FileAccessThread {
    DirectoryProcess process;
    uint32_t id = 0;
    uint64_t created = 0;
    bool operator==(const FileAccessThread&) const = default;
};
struct FileAccessScopeBinding {
    uint64_t resource = 0, restore_resource = 0;
    std::string object, restore_object;
    FileAccessBorrowBinding borrow;
    FileAccessScopeMode mode = FileAccessScopeMode::Process;
    bool operator==(const FileAccessScopeBinding&) const = default;
};
struct FileAccessScopePreparation {
    FileAccessScopeBinding binding;
    FileAccessThread thread;
    bool operator==(const FileAccessScopePreparation&) const = default;
};
enum class FileAccessScopeApi : uint8_t {
    OpenPrevious = 1, PreviousStatistics, PreviousUser, PreviousSession,
    TargetStatistics, SetTarget, Call, ClosePrevious, CloseVerification, Restore,
};
struct FileAccessScopeIntent {
    std::string object;
    uint64_t sequence = 0, handle = 0;
    FileAccessScopeApi api = FileAccessScopeApi::OpenPrevious;
    bool cleanup = false;
    FileAccessThread thread;
    bool operator==(const FileAccessScopeIntent&) const = default;
};
struct FileAccessScopeResult {
    uint64_t sequence = 0, handle = 0, verification = 0;
    FileAccessScopeApi api = FileAccessScopeApi::OpenPrevious;
    uint8_t executed = 0;
    std::array<uint32_t, 4> values{}, errors{};
    FileAccessResult query;
    bool no_change = false;
    std::string detail;
    bool operator==(const FileAccessScopeResult&) const = default;
};
struct FileAccessRestorePreparation {
    FileAccessScopePreparation scope;
    uint64_t previous = 0;
    bool no_token = false;
    FileAccessIdentity identity;
    bool operator==(const FileAccessRestorePreparation&) const = default;
};
struct FileAccessScopeStatus {
    std::string object, error;
    uint64_t sequence = 0, previous = 0, verification = 0;
    bool observed = false, ordinary_closed = false, calling = false, effects_known = false;
    bool previous_known = false, no_token = false, target_checked = false;
    bool started = false, callback_entered = false, callback_exited = false, callback_succeeded = false;
    bool restored = false, thread_exited = false, previous_closed = true, verification_closed = true;
    bool restoration_verified = false, run_succeeded = false;
    FileAccessIdentity previous_identity;
    bool complete() const { return observed && ordinary_closed && !calling && effects_known && previous_closed && verification_closed &&
        (!started || (restored && thread_exited)) && error.empty(); }
};
class FileAccessScopeUse {
    friend class detail::FileAccessScope;
    struct State {
        const FileAccessScopePreparation preparation;
        const std::function<bool()> original_thread_active;
    };
    std::shared_ptr<const State> state_;
    FileAccessScopeUse(FileAccessScopePreparation preparation, std::function<bool()> active)
        : state_(std::make_shared<const State>(std::move(preparation), std::move(active))) {}
public:
    FileAccessScopeUse() = default;
    const FileAccessScopePreparation& preparation() const {
        static const FileAccessScopePreparation empty;
        return state_ ? state_->preparation : empty;
    }
    bool ready() const { return state_ && state_->original_thread_active && state_->original_thread_active(); }
};
class IObservedFileAccessScope {
public:
    virtual ~IObservedFileAccessScope() = default;
    virtual bool ready() const = 0;
    virtual bool run(const std::function<bool(const FileAccessScopeUse&, std::string*)>&, std::string*) = 0;
    virtual void close_admission() = 0;
    virtual FileAccessScopeStatus status() const = 0;
    // Only reconciles original observations and closes independently owned
    // handles. Never restores a thread token from a replacement worker.
    virtual FileAccessScopeStatus cleanup() = 0;
};
struct FileAccessScopeObserver {
    FileAccessScopeBinding binding;
    std::function<bool(std::shared_ptr<IObservedFileAccessScope>)> retain_original;
    std::function<bool(const FileAccessScopePreparation&)> prepare_owner;
    std::function<bool(const FileAccessScopeIntent&)> prepare, not_submitted;
    std::function<bool(const FileAccessScopeResult&)> complete;
    std::function<bool(const FileAccessRestorePreparation&, const FileAccessScopeIntent&)> prepare_restore;
    std::function<bool(const FileAccessScopeResult&)> complete_restore;
    std::function<bool()> recover_cleanup;
};
using FileAccessScopeApiProvider = std::function<std::optional<FileAccessScopeResult>(const FileAccessScopeIntent&)>;
std::shared_ptr<IObservedFileAccessScope> create_observed_file_access_scope(std::shared_ptr<IOriginalFileAccessBorrow>,
    FileAccessScopeObserver, std::string*, FileAccessScopeApiProvider = {});
} // namespace chast
