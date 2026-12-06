#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace chast {
class ControlCleanupDirectoryBorrowJournal;
class ControlCleanupBarrierJournal;
struct CleanupBarrierRef {
    uint64_t resource = 0;
    std::string object;
    bool operator==(const CleanupBarrierRef&) const = default;
};
struct DirectoryIdentity {
    uint64_t volume = 0, created = 0;
    std::array<uint8_t, 16> file_id{};
    uint32_t attributes = 0, links = 0;
    bool operator==(const DirectoryIdentity&) const = default;
    bool same_object(const DirectoryIdentity& other) const {
        return volume == other.volume && file_id == other.file_id && created == other.created;
    }
};
struct DirectoryProcess {
    uint32_t pid = 0, session = 0;
    uint64_t created = 0;
    std::string sid;
    bool operator==(const DirectoryProcess&) const = default;
};
struct DirectoryAnchor {
    uint64_t handle = 0; // original process only; never adopted by a new process
    DirectoryIdentity identity;
    bool operator==(const DirectoryAnchor&) const = default;
};
enum class DirectoryChildKind : uint8_t { Directory = 1, File };
struct DirectoryChildRef {
    uint64_t resource = 0;
    std::string object;
    DirectoryChildKind kind = DirectoryChildKind::Directory;
    bool operator==(const DirectoryChildRef&) const = default;
};
struct DirectoryBorrowBinding {
    uint64_t resource = 0, parent_resource = 0;
    std::string object, parent_object;
    DirectoryChildRef child;
    DirectoryProcess process;
    DirectoryAnchor root;
    std::wstring path;
    bool operator==(const DirectoryBorrowBinding&) const = default;
};
class IOriginalDirectoryBorrow {
public:
    virtual ~IOriginalDirectoryBorrow() = default;
    virtual const DirectoryBorrowBinding& binding() const = 0;
    virtual bool ready() const = 0;
    virtual bool released() const = 0;
    // Logical return only after the original child's durable native proof.
    // Never closes the borrowed parent's Windows handle.
    virtual bool finish(std::string*) = 0;
};
struct DirectoryBorrowObserver {
    uint64_t resource = 0, parent_resource = 0;
    std::string object;
    DirectoryChildRef child;
    std::function<bool(const DirectoryBorrowBinding&)> prepare, complete;
};
bool encode_directory_borrow_binding(const DirectoryBorrowBinding&, std::vector<uint8_t>&, std::string*);
struct DirectoryPreparation {
    std::string object_id;
    DirectoryProcess process;
    std::wstring parent, leaf;
    bool named_child = false;
    std::vector<DirectoryAnchor> anchors; // pinned root-to-parent order
    std::optional<DirectoryBorrowBinding> borrowed_parent;
    std::optional<CleanupBarrierRef> cleanup_barrier;
    bool operator==(const DirectoryPreparation&) const = default;
};
enum class DirectoryApi : uint8_t { Create = 1, QueryIdentity, Delete, CloseRoot, Probe, CloseProbe, CloseAnchor };
struct DirectoryIntent {
    std::string object_id;
    uint64_t sequence = 0, handle = 0;
    DirectoryApi api = DirectoryApi::Create;
    uint32_t anchor = 0;
    bool cleanup = false;
};
// QueryIdentity saves both FileIdInfo and BY_HANDLE_FILE_INFORMATION results.
// Probe saves Open, FileIdInfo, BY_HANDLE_FILE_INFORMATION, Close in that order.
// Create saves the exact NTSTATUS, IO_STATUS_BLOCK.Information and handle.
struct DirectoryResult {
    uint64_t sequence = 0, handle = 0, information = 0;
    uint32_t io_status = 0;
    DirectoryApi api = DirectoryApi::Create;
    uint8_t executed = 0;
    std::array<uint32_t, 4> values{}, errors{};
    DirectoryIdentity identity;
    bool operator==(const DirectoryResult&) const = default;
};
struct DirectoryCleanupStatus {
    std::string object_id, error;
    uint64_t sequence = 0;
    bool observed = false, ordinary_closed = false, effects_known = false, calling = false;
    bool creation_known = false, created = false, identity_known = false;
    bool delete_accepted = false, root_closed = false, probe_closed = false;
    bool namespace_resolved = false, anchors_closed = false, children_closed = true;
    DirectoryIdentity identity;
    bool complete() const {
        return observed && ordinary_closed && effects_known && !calling && creation_known && root_closed && probe_closed &&
            anchors_closed && children_closed && (!created || (identity_known && delete_accepted && namespace_resolved)) && error.empty();
    }
};
class IObservedDirectory {
public:
    virtual ~IObservedDirectory() = default;
    virtual const std::wstring& path() const = 0;
    virtual bool ready() const = 0;
    virtual void close_admission() = 0;
    virtual bool watch_borrow(const std::shared_ptr<ControlCleanupDirectoryBorrowJournal>&) { return false; }
    virtual std::shared_ptr<IOriginalDirectoryBorrow> borrow_child(DirectoryBorrowObserver, std::string* error) {
        if (error) *error = "directory backend has no original child borrow capability"; return {};
    }
    // Runs only this original owner. A host must schedule potentially blocking
    // filesystem operations on a retained resource runner.
    virtual DirectoryCleanupStatus cleanup() = 0;
    virtual DirectoryCleanupStatus status() const = 0;
};
enum class DirectoryRecovery { Blocked, NoPreparation, Retiring };
struct DirectoryObserver {
    std::string object_id;
    std::wstring child_name; // fixed by the original plan, never a path to adopt
    std::optional<CleanupBarrierRef> cleanup_barrier;
    std::function<bool(std::shared_ptr<IObservedDirectory>)> retain_original;
    std::function<bool(const DirectoryPreparation&)> prepare_owner;
    std::function<bool(const DirectoryIntent&)> prepare, not_submitted;
    std::function<bool(const DirectoryResult&)> complete;
    std::function<DirectoryRecovery(uint64_t)> recover_cleanup;
    std::function<std::shared_ptr<IOriginalDirectoryBorrow>(std::string*)> borrow_parent;
};
using DirectoryApiProvider = std::function<std::optional<DirectoryResult>(const DirectoryIntent&)>;
// Creates an empty root atomically relative to its pinned parent. Cleanup
// refuses nonempty roots; child/file owners must settle their own artifacts.
// Optional API overrides are isolated test seams. Unhandled calls use Windows.
std::shared_ptr<IObservedDirectory> create_observed_directory(const std::filesystem::path& parent,
    DirectoryObserver, std::string* error, DirectoryApiProvider = {});
std::shared_ptr<IObservedDirectory> create_observed_child_directory(DirectoryObserver, std::string*, DirectoryApiProvider = {});
}
