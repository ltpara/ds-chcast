#pragma once
#include "chast/file_access_scope.h"

namespace chast {
class IObservedFileObject;
struct FileSourceRequest {
    uint32_t transfer_id = 0;
    std::string generation;
    std::wstring final_leaf;
    bool operator==(const FileSourceRequest&) const = default;
};
struct FileSourceBinding {
    uint64_t resource = 0, file_resource = 0;
    std::string object, file_object;
    FileSourceRequest request;
    FileAccessScopePreparation access;
    CleanupBarrierRef barrier;
    bool operator==(const FileSourceBinding&) const = default;
};
// Taken from the separately retained original native file journal. These
// fields describe the original result even when its durable ack was lost.
struct FileSourceNativeEvidence {
    uint64_t sequence = 0, handle = 0, offset = 0, length = 0, position = 0;
    uint32_t requested = 0, transferred = 0;
    uint8_t api = 0;
    bool submitted = false, observed = false, acknowledged = false, succeeded = false;
    DirectoryIdentity identity;
    std::array<uint8_t, 32> preparation{}, bytes{};
    std::vector<uint8_t> intent, result;
    bool operator==(const FileSourceNativeEvidence&) const = default;
};
enum class FileSourceApi : uint8_t { Bind = 1, HashStart, HashChunk, HashFinish, Read, Seek, Release };
struct FileSourceIntent {
    std::string object;
    uint64_t sequence = 0, native_sequence = 0, handle = 0, offset = 0;
    uint32_t requested = 0;
    FileSourceApi api = FileSourceApi::Bind;
    bool cleanup = false;
    bool operator==(const FileSourceIntent&) const = default;
};
struct FileSourceResult {
    uint64_t sequence = 0, count = 0, hashed = 0, position = 0;
    FileSourceApi api = FileSourceApi::Bind;
    bool success = false, eof = false;
    std::array<uint8_t, 32> digest{};
    FileSourceNativeEvidence native;
    std::string error;
    bool operator==(const FileSourceResult&) const = default;
};
struct FileSourceCallStatus {
    FileSourceBinding binding;
    uint64_t sequence = 0, hashed = 0, position = 0, returned_reads = 0;
    bool observed = false, ordinary_closed = false, calling = false, calls_drained = false;
    bool effects_known = false, bound = false, hash_started = false, hash_finished = false, hash_returned = false;
    bool hash_released = true, source_released = false;
    std::array<uint8_t, 32> digest{};
    std::string error;
    bool complete() const { return observed && ordinary_closed && !calling && calls_drained && effects_known &&
        hash_released && source_released && error.empty(); }
};
struct FileSourceCallObservation {
    std::function<FileSourceCallStatus()> read;
    std::function<void()> close_admission;
    std::function<bool()> retry;
    FileSourceCallStatus status() const { return read ? read() : FileSourceCallStatus{}; }
};
struct FileSourceObserver {
    FileSourceBinding binding;
    std::function<bool(FileSourceCallObservation)> retain_original;
    std::function<bool(const std::shared_ptr<IObservedFileObject>&, std::string*)> accept_file;
    std::function<bool(FileSourceNativeEvidence&, std::string*)> native_evidence;
    std::function<bool()> native_verified;
    std::function<bool(const FileSourceIntent&)> prepare, not_submitted;
    std::function<bool(const FileSourceResult&)> complete;
    std::function<bool()> recover_cleanup;
};
} // namespace chast
