#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace chast {
class BlockInputOwner;
struct BlockInputThreadContext {
    uint32_t thread_id = 0;
    uint64_t thread_created = 0;
    std::string window_station, desktop;
    bool operator==(const BlockInputThreadContext&) const = default;
};
struct BlockInputIntent {
    std::string object_id;
    BlockInputThreadContext thread;
    uint64_t sequence = 0;
    bool block = false, cleanup = false;
};
struct BlockInputResult {
    uint64_t sequence = 0;
    uint32_t return_value = 0, last_error = 0;
    bool succeeded = false;
};
struct BlockInputCleanupStatus {
    bool observed = false, ordinary_closed = false, active = false, effects_known = false;
    bool calling = false, worker_finished = false, thread_joined = false;
    size_t queued = 0;
    std::string object_id, error;
    BlockInputThreadContext thread;
    uint64_t api_sequence = 0;
    bool complete() const {
        return observed && ordinary_closed && !active && effects_known && !calling &&
            !queued && worker_finished && thread_joined && error.empty();
    }
};
struct BlockInputObserver {
    std::string object_id;
    std::function<bool(std::shared_ptr<BlockInputOwner>)> retain_original;
    std::function<bool(const BlockInputThreadContext&)> prepare_owner;
    std::function<bool(const BlockInputIntent&)> prepare, not_submitted;
    std::function<bool(const BlockInputResult&)> complete;
    std::function<bool(uint64_t)> recover_cleanup;
};
struct BlockInputApiReturn { uint32_t value = 0, last_error = 0; std::string error; };
using BlockInputApiProvider = std::function<BlockInputApiReturn(const BlockInputIntent&)>;
using BlockInputThreadProvider = std::function<bool(BlockInputThreadContext&, std::string*)>;
bool capture_block_input_thread(BlockInputThreadContext&, std::string*);

// Internal backend interface; the original BlockInputOwner retains the thread.
class IObservedBlockInput {
public:
    virtual ~IObservedBlockInput() = default;
    virtual bool change(bool, std::string*) = 0;
    virtual bool released() const = 0;
    virtual BlockInputCleanupStatus status() const = 0;
    virtual BlockInputCleanupStatus cleanup() = 0;
};
}
