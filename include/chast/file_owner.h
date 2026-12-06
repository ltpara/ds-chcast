#pragma once

#include "chast/directory_owner.h"
#include "chast/file_receive_observer.h"
#include "chast/file_source_observer.h"
#include <span>

namespace chast {
// Windows file identity has the same volume/file-id/creation fields as an
// anchor; attributes are checked as a file rather than a directory.
using FileObjectIdentity = DirectoryIdentity;
enum class FileObjectMode : uint8_t { Temporary = 1, Source, Staging, Resume };
inline bool temporary_file_object(FileObjectMode mode) { return mode == FileObjectMode::Temporary || mode == FileObjectMode::Staging; }
inline bool writable_file_object(FileObjectMode mode) { return temporary_file_object(mode) || mode == FileObjectMode::Resume; }
enum class FileObjectApi : uint8_t { Open = 1, QueryIdentity, Read, Write, Seek, Flush, Publish, Delete, Close, Probe, CloseProbe, CloseAnchor, QueryName, Truncate };
inline constexpr uint32_t kFileObjectChunk = 1024 * 1024;
inline constexpr uint32_t kFileObjectNameCapacity = 16000;
struct FileObjectPreparation {
    std::string object_id;
    DirectoryProcess process;
    FileObjectMode mode = FileObjectMode::Temporary;
    std::wstring parent, leaf;
    std::vector<DirectoryAnchor> anchors;
    std::optional<DirectoryBorrowBinding> borrowed_parent;
    std::optional<CleanupBarrierRef> cleanup_barrier;
    std::optional<FileReceiveBinding> receive_binding;
    std::optional<FileReceiveSidecarBinding> sidecar_binding;
    std::optional<FileSourceBinding> source_binding;
    bool operator==(const FileObjectPreparation&) const = default;
};
struct FileObjectIntent {
    std::string object_id;
    uint64_t sequence = 0, handle = 0, offset = 0;
    FileObjectApi api = FileObjectApi::Open;
    uint32_t anchor = 0, requested = 0;
    bool cleanup = false, replace = false;
    std::wstring leaf;
    std::array<uint8_t, 32> digest{}; // immutable original Write bytes
};
// Query: FileIdInfo, BY_HANDLE_FILE_INFORMATION, GetFileSizeEx.
// Probe: Open, those three queries, Close. Read also preserves the computed
// digest of its exact original returned bytes; Publish preserves NTSTATUS and
// IO_STATUS_BLOCK rather than converting them to BOOL. Caller bytes publish only
// after that result is saved. No plaintext file contents are journaled.
struct FileObjectResult {
    uint64_t sequence = 0, handle = 0, information = 0, length = 0, position = 0;
    uint32_t io_status = 0, transferred = 0;
    FileObjectApi api = FileObjectApi::Open;
    uint8_t executed = 0;
    std::array<uint32_t, 5> values{}, errors{};
    FileObjectIdentity identity;
    std::array<uint8_t, 32> digest{};
    std::wstring name; // exact QueryName output; empty for every other API
    bool operator==(const FileObjectResult&) const = default;
};
struct FileObjectCleanupStatus {
    std::string object_id, error;
    uint64_t sequence = 0, position = 0, length = 0; // exact latest QueryIdentity length
    FileObjectMode mode = FileObjectMode::Temporary;
    bool observed = false, ordinary_closed = false, effects_known = false, calling = false;
    bool open_known = false, opened = false, identity_known = false, position_known = true;
    bool data_flushed = false, published = false, delete_accepted = false, file_closed = false, probe_closed = false;
    bool publication_uncertain = false, publication_observed = false;
    bool namespace_resolved = false, anchors_closed = false;
    std::wstring published_leaf;
    std::wstring publication_attempted_leaf;
    FileObjectIdentity identity;
    bool complete() const {
        return observed && ordinary_closed && effects_known && !calling && !publication_uncertain && open_known && file_closed && probe_closed &&
            anchors_closed && (!opened || (identity_known && (mode == FileObjectMode::Source || mode == FileObjectMode::Resume || (mode == FileObjectMode::Temporary && published && data_flushed && !published_leaf.empty()) ||
                (delete_accepted && namespace_resolved)))) && error.empty();
    }
};
class IObservedFileObject {
public:
    virtual ~IObservedFileObject() = default;
    virtual const std::wstring& path() const = 0;
    virtual bool ready() const = 0;
    virtual bool read(std::span<uint8_t>, size_t& received, std::string*) = 0;
    virtual bool write(std::span<const uint8_t>, size_t& written, std::string*) = 0;
    virtual bool seek(uint64_t, std::string*) = 0;
    virtual bool flush(std::string*) = 0;
    virtual bool refresh_identity(std::string* error) { if (error) *error = "file owner has no identity refresh"; return false; }
    // Dedicated resumed owner only. Ordinary sources/temporary receivers
    // have no truncate operation; their existing implementations may refuse.
    virtual bool truncate(uint64_t, std::string* error) { if (error) *error = "file owner has no truncate authority"; return false; }
    // Same pinned parent, original file handle. Successful publish closes
    // ordinary admission. Temporary retains the published file; Staging may
    // delete its original file only after its durable lifetime barrier.
    virtual bool publish(const std::wstring& leaf, bool replace, std::string*) = 0;
    virtual void close_admission() = 0;
    virtual FileObjectCleanupStatus cleanup() = 0;
    virtual FileObjectCleanupStatus status() const = 0;
};
enum class FileObjectRecovery { Blocked, NoPreparation, Retiring };
struct FileObjectObserver {
    std::string object_id;
    std::optional<CleanupBarrierRef> cleanup_barrier;
    std::optional<FileReceiveBinding> receive_binding;
    std::optional<FileReceiveSidecarBinding> sidecar_binding;
    std::optional<FileSourceBinding> source_binding;
    std::optional<FileAccessScopeUse> source_access;
    std::function<bool(std::shared_ptr<IObservedFileObject>)> retain_original;
    std::function<bool(const FileObjectPreparation&)> prepare_owner;
    std::function<bool(const FileObjectIntent&)> prepare, not_submitted;
    std::function<bool(const FileObjectResult&)> complete;
    // Additional revocation only; it cannot replace prepare's authority.
    // Rechecked after Intent acknowledgment, immediately before native I/O.
    std::function<bool()> ordinary_admitted;
    std::function<FileObjectRecovery(uint64_t)> recover_cleanup;
    std::function<std::shared_ptr<IOriginalDirectoryBorrow>(std::string*)> borrow_parent;
};
using FileObjectApiProvider = std::function<std::optional<FileObjectResult>(const FileObjectIntent&)>;
bool valid_file_object_leaf(const std::wstring&);
enum class FileObjectNameDisposition { Unknown, Temporary, Published };
FileObjectNameDisposition file_object_name_disposition(const FileObjectPreparation&, const std::wstring& attempted_leaf, const std::wstring& original_name);
// Temporary uses an atomic FILE_CREATE and producer nonce, never truncates
// an existing path. Source opens an existing plain file read-only. The
// original owner is retained before either operation begins.
std::shared_ptr<IObservedFileObject> create_observed_file_object(const std::filesystem::path& parent,
    FileObjectMode, const std::wstring& source_leaf, FileObjectObserver, std::string*, FileObjectApiProvider = {});
std::shared_ptr<IObservedFileObject> create_observed_child_file_object(FileObjectMode,
    const std::wstring& source_leaf, FileObjectObserver, std::string*, FileObjectApiProvider = {});
}
