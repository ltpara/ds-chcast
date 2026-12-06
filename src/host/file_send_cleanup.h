#pragma once

#include "chast/file_cleanup.h"
#include "chast/control_cleanup_barrier.h"
#include "chast/control_cleanup_source.h"
#include <chrono>
#include <limits>
#include <vector>

namespace chast {
namespace detail {
struct FileSendCleanupState {
    std::mutex mutex;
    FileCleanupStatus status;
    std::vector<FileCleanupObservation> files;
    std::vector<FileSourceCallObservation> readers;
    size_t access_owners = 0;
    size_t calls = 0;
    bool worker_finished = true;
    std::atomic<bool> cancelled{false};
    std::atomic<int64_t> deadline{(std::numeric_limits<int64_t>::max)()};
};
}
struct FileSendAccess {
    std::shared_ptr<void> token;
    std::shared_ptr<detail::FileSendCleanupState> state;
    ~FileSendAccess() {
        token.reset();
        std::lock_guard lock(state->mutex);
        state->status.access_released = --state->access_owners == 0;
    }
};

// Result/obligation state only. Access leases live in the real pending work,
// worker and sending snapshots; retaining an observation never keeps a token.
class FileSendCleanup {
    using Clock = std::chrono::steady_clock;
public:
    class Call {
    public:
        explicit Call(std::shared_ptr<detail::FileSendCleanupState> state) : state_(std::move(state)) {
            std::lock_guard lock(state_->mutex);
            ++state_->calls; state_->status.calls_drained = false;
        }
        Call(const Call&) = delete;
        ~Call() {
            std::lock_guard lock(state_->mutex);
            state_->status.calls_drained = --state_->calls == 0 && state_->status.cleanup_requested;
        }
    private:
        std::shared_ptr<detail::FileSendCleanupState> state_;
    };
    Call call() const { return Call(state_); }
    FileSendCleanup(uint32_t transfer_id, std::string name) : state_(std::make_shared<detail::FileSendCleanupState>()) {
        auto& value = state_->status;
        value.observed = true; value.resource = "file_send";
        value.transfer_id = transfer_id; value.name = std::move(name);
        value.file_closed = value.hash_closed = value.artifacts_resolved = true;
        value.disposition = FileCleanupDisposition::NoFiles;
    }
    std::shared_ptr<FileSendAccess> access(std::shared_ptr<void> token) {
        if (!token) return {};
        auto value = std::make_shared<FileSendAccess>();
        value->state = state_; value->token = std::move(token);
        std::lock_guard lock(state_->mutex);
        ++state_->access_owners; state_->status.access_released = false;
        return value;
    }
    void add(FileCleanupObservation file) {
        std::lock_guard lock(state_->mutex); state_->files.push_back(std::move(file));
    }
    void add_source(FileSourceCallObservation reader) {
        std::lock_guard lock(state_->mutex); state_->readers.push_back(std::move(reader));
    }
    FileCleanupStatus original_status() const { std::lock_guard lock(state_->mutex); return state_->status; }
    // Quiescence is observed independently of physical native file/token Close.
    // Requiring observe().complete() here would make Close wait on itself.
    CleanupBarrierProof original_exit_proof() const {
        FileCleanupStatus value; std::vector<FileSourceCallObservation> readers;
        { std::lock_guard lock(state_->mutex); value = state_->status; readers = state_->readers; }
        CleanupBarrierProof proof{true, value.cleanup_requested && value.calls_drained && value.worker_joined && value.access_released && !value.in_progress, {'C','S','Q','1'}};
        const auto number = [&](uint64_t n) { for (unsigned i = 0; i < 8; ++i) proof.evidence.push_back(static_cast<uint8_t>(n >> (8 * i))); };
        number(value.transfer_id); number(readers.size());
        for (const auto& reader : readers) {
            const auto s = reader.status(); std::vector<uint8_t> binding;
            if (!s.complete() || !encode_file_source_binding(s.binding, binding, nullptr)) { proof.complete = false; continue; }
            number(binding.size()); proof.evidence.insert(proof.evidence.end(), binding.begin(), binding.end());
            number(s.sequence); number(s.hashed); number(s.position); number(s.returned_reads); number(s.hash_returned);
            proof.evidence.insert(proof.evidence.end(), s.digest.begin(), s.digest.end());
        }
        return proof;
    }
    bool worker_started() {
        std::lock_guard lock(state_->mutex);
        if (state_->status.cleanup_requested) return false;
        state_->status.worker_joined = false; state_->worker_finished = false;
        return true;
    }
    void worker_finished() { std::lock_guard lock(state_->mutex); state_->worker_finished = true; }
    bool worker_has_finished() const { std::lock_guard lock(state_->mutex); return state_->worker_finished; }
    void worker_joined() { std::lock_guard lock(state_->mutex); state_->status.worker_joined = true; }
    void retire() {
        state_->cancelled = true;
        std::lock_guard lock(state_->mutex);
        state_->status.cleanup_requested = true;
        state_->status.calls_drained = state_->calls == 0;
    }
    void cancel() { state_->cancelled = true; }
    static int64_t deadline_value(Clock::time_point value) {
        return value == (Clock::time_point::max)() ? (std::numeric_limits<int64_t>::max)() :
            std::chrono::duration_cast<std::chrono::nanoseconds>(value.time_since_epoch()).count();
    }
    void deadline(int64_t value) { state_->deadline = value; }
    bool cancelled() const {
        return state_->cancelled.load() || deadline_value(Clock::now()) >= state_->deadline.load();
    }
    FileCleanupObservation observe() const {
        auto state = state_;
        auto read = [state] {
            FileCleanupStatus value;
            std::vector<FileCleanupObservation> files;
            { std::lock_guard lock(state->mutex); value = state->status; files = state->files; }
            for (const auto& file : files) {
                const auto result = file.status();
                value.cleanup_requested = value.cleanup_requested && result.cleanup_requested;
                value.calls_drained = value.calls_drained && result.calls_drained;
                value.file_closed = value.file_closed && result.file_closed;
                value.hash_closed = value.hash_closed && result.hash_closed;
                value.artifacts_resolved = value.artifacts_resolved && result.artifacts_resolved;
                value.in_progress = value.in_progress || result.in_progress;
                value.retryable = value.retryable && result.retryable;
                if (value.error.empty()) value.error = result.error;
            }
            return value;
        };
        return FileCleanupObservation(read, [state, read] {
            std::vector<FileCleanupObservation> files;
            { std::lock_guard lock(state->mutex); files = state->files; }
            bool done = true;
            for (const auto& file : files) if (!file.complete()) done = file.retry() && done;
            return done && read().complete();
        });
    }
private:
    std::shared_ptr<detail::FileSendCleanupState> state_;
};
} // namespace chast
