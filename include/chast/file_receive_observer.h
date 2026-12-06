#pragma once

#include "chast/directory_owner.h"

namespace chast {
class IObservedFileObject;
struct FileReceiveOfferBinding {
    uint32_t transfer_id = 0;
    std::string generation;
    uint64_t size = 0;
    std::array<uint8_t, 32> digest{};
    std::wstring final_leaf;
    bool operator==(const FileReceiveOfferBinding&) const = default;
};
struct FileReceiveBinding {
    uint64_t resource = 0, file_resource = 0;
    std::string object, file_object;
    FileReceiveOfferBinding offer;
    CleanupBarrierRef barrier;
    bool sidecar_required = false; // native body Write requires durable metadata
    bool operator==(const FileReceiveBinding&) const = default;
};
struct FileReceiveSidecarBinding {
    FileReceiveBinding receive;
    DirectoryIdentity payload_identity;
    std::wstring payload_parent;
    std::array<uint8_t, 32> payload_preparation{};
    bool operator==(const FileReceiveSidecarBinding&) const = default;
};
inline constexpr uint64_t kMaxReceiveCheckpoints = 1024;
struct FileReceiveCheckpoint {
    FileReceiveBinding binding;
    uint64_t ordinal = 0, offset = 0, flush_sequence = 0;
    std::array<uint8_t, 32> prefix_digest{};
    bool operator==(const FileReceiveCheckpoint&) const = default;
};
// Only the original receiver's calls and its hash state. The native staging
// file belongs to a separate owner and closes after the lifetime barrier.
struct FileReceiveCallStatus {
    FileReceiveBinding binding;
    bool observed = false, ordinary_closed = false, calls_drained = false, hash_released = false;
    // Retained before native Flush; its sequence is filled only on a durably
    // acknowledged native return. This is an observation, not resume authority.
    std::optional<FileReceiveCheckpoint> checkpoint;
    bool complete() const { return observed && ordinary_closed && calls_drained && hash_released; }
};
struct FileReceiveCallObservation {
    std::function<FileReceiveCallStatus()> read;
    std::function<void()> close_admission;
    std::function<bool()> retry;
    FileReceiveCallStatus status() const { return read ? read() : FileReceiveCallStatus{}; }
};
struct FileReceiveObserver {
    FileReceiveBinding binding;
    std::function<bool(FileReceiveCallObservation)> retain_original;
    std::function<bool(const std::shared_ptr<IObservedFileObject>&, std::string*)> accept_file;
    std::function<bool(const std::shared_ptr<IObservedFileObject>&, std::string*)> ensure_sidecar;
    std::function<bool(uint64_t, const std::array<uint8_t, 32>&, std::string*)> confirm_digest;
    std::function<bool(const FileReceiveCheckpoint&, std::string*)> confirm_checkpoint;
    std::function<bool(const FileReceiveCheckpoint&)> checkpoint_confirmed;
    std::function<bool()> file_verified;
    std::function<bool()> file_opened;
};
} // namespace chast
