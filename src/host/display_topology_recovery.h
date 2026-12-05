#pragma once

#include <chrono>
#include <map>
#include <mutex>
#include <utility>
#include "chast/display_privacy.h"
#include "chast/display_cleanup.h"

namespace chast {
// Listener-scoped ownership and evidence. No worker/capture/callback is kept
// after a viewer leaves; only the platform recovery backend survives.
class DisplayTopologyRecovery {
    using Clock = std::chrono::steady_clock;
    struct Entry {
        explicit Entry(std::unique_ptr<DisplayPrivacyBackend> value) : backend(std::move(value)) {}
        std::unique_ptr<DisplayPrivacyBackend> backend;
        mutable std::mutex operation;
        uint64_t id = 0;
        bool pending = false, departed = false;
        Clock::time_point due{};
        std::string error;
        std::shared_ptr<detail::DisplayCleanupResult> result =
            std::make_shared<detail::DisplayCleanupResult>();
    };
    struct State {
        std::mutex mutex;
        uint64_t next_id = 1, restored = 0, skipped = 0;
        std::map<uint64_t, std::shared_ptr<Entry>> entries;
    };
    static void record(const std::shared_ptr<State>& state, const std::shared_ptr<Entry>& entry,
                       bool complete, const std::string& error, bool in_progress = false) {
        // Called with entry.operation held. Counts are consumed exactly once.
        const auto outcome = entry->backend->restore_result();
        complete = complete && outcome != DisplayTopologyRestore::Failed;
        bool departed;
        {
            std::lock_guard lock(state->mutex);
            const auto found = state->entries.find(entry->id);
            if (found == state->entries.end()) return;
            departed = entry->departed;
            if (complete) {
                if (outcome == DisplayTopologyRestore::Restored) ++state->restored;
                if (outcome == DisplayTopologyRestore::Skipped) ++state->skipped;
                state->entries.erase(found);
                entry->id = 0; entry->pending = false; entry->error.clear();
            } else {
                entry->pending = true;
                entry->error = error.empty() ? "display topology recovery remains pending" : error;
                entry->due = Clock::now() + std::chrono::milliseconds(500);
            }
        }
        // Drop a completed departed backend before publishing its final result.
        if (complete && departed) entry->backend.reset();
        std::lock_guard lock(entry->result->mutex);
        auto& status = entry->result->status;
        status.in_progress = in_progress;
        if (in_progress) ++status.restore_attempts;
        status.error = complete ? std::string{} : entry->error;
        status.outcome = complete
            ? outcome == DisplayTopologyRestore::Restored ? DisplayCleanupOutcome::Restored
                : outcome == DisplayTopologyRestore::Skipped ? DisplayCleanupOutcome::PreservedExternal
                : DisplayCleanupOutcome::Unchanged
            : in_progress ? DisplayCleanupOutcome::Unknown : DisplayCleanupOutcome::Failed;
    }
    class Tracked final : public DisplayPrivacyBackend {
    public:
        Tracked(std::shared_ptr<State> state, std::unique_ptr<DisplayPrivacyBackend> backend)
            : state_(std::move(state)), entry_(std::make_shared<Entry>(std::move(backend))) {
            entry_->result->status.resource = "display_topology";
            entry_->result->status.observed = true;
        }
        ~Tracked() override {
            std::lock_guard operation(entry_->operation);
            bool pending;
            {
                std::lock_guard lock(state_->mutex);
                pending = entry_->id != 0;
                if (pending) {
                    entry_->departed = entry_->pending = true;
                    entry_->due = {};
                    if (entry_->error.empty()) entry_->error = "departed viewer's display topology recovery is pending";
                }
            }
            if (!pending) entry_->backend.reset();
            std::lock_guard lock(entry_->result->mutex);
            entry_->result->status.owner_released = true;
            if (pending) entry_->result->status.error = entry_->error;
        }
        DisplayCleanupObservation observe() const { return DisplayCleanupObservation(entry_->result); }
        bool arm(std::string* error) override {
            std::lock_guard operation(entry_->operation);
            {
                std::lock_guard lock(state_->mutex);
                if (entry_->id) { if (error) *error = "display topology recovery is already owned"; return false; }
                if (!state_->entries.empty()) {
                    if (error) *error = "another connection owns the temporary display topology or its recovery";
                    return false;
                }
                // Reserve before the potentially slow platform arm.
                entry_->id = state_->next_id++;
                entry_->pending = entry_->departed = false; entry_->error.clear();
                state_->entries.emplace(entry_->id, entry_);
            }
            if (entry_->backend->arm(error)) {
                std::lock_guard lock(entry_->result->mutex);
                auto& status = entry_->result->status;
                status.recovery_id = entry_->id;
                status.restoration_required = true;
                status.outcome = DisplayCleanupOutcome::Unknown;
                status.error.clear();
                return true;
            }
            std::lock_guard lock(state_->mutex);
            state_->entries.erase(entry_->id); entry_->id = 0;
            return false;
        }
        bool prepare(std::wstring* device, std::string* error) override {
            std::lock_guard lock(entry_->operation); return entry_->backend->prepare(device, error);
        }
        bool isolate(std::string* error) override {
            std::lock_guard lock(entry_->operation); return entry_->backend->isolate(error);
        }
        bool intact(std::string* error) override {
            std::lock_guard lock(entry_->operation); return entry_->backend->intact(error);
        }
        bool toggle(const std::wstring& device, bool enabled, std::vector<std::wstring>* monitors, std::string* error) override {
            std::lock_guard lock(entry_->operation); return entry_->backend->toggle(device, enabled, monitors, error);
        }
        bool configure(uint32_t count, std::vector<std::wstring>* monitors, std::string* error) override {
            std::lock_guard lock(entry_->operation); return entry_->backend->configure(count, monitors, error);
        }
        bool restore(std::string* error) override {
            std::lock_guard operation(entry_->operation);
            record(state_, entry_, false, "display topology recovery is in progress", true);
            std::string detail;
            const bool complete = entry_->backend->restore(&detail);
            record(state_, entry_, complete, detail);
            if (error) *error = detail;
            return complete;
        }
        DisplayTopologyRestore restore_result() const override {
            std::lock_guard lock(entry_->operation); return entry_->backend->restore_result();
        }
    private:
        std::shared_ptr<State> state_;
        std::shared_ptr<Entry> entry_;
    };
public:
    struct Status { uint32_t pending = 0; uint64_t restored = 0, skipped = 0; std::string error; };
    std::unique_ptr<DisplayPrivacyBackend> track(std::unique_ptr<DisplayPrivacyBackend> backend) {
        return backend ? std::make_unique<Tracked>(state_, std::move(backend)) : nullptr;
    }
    static DisplayCleanupObservation observe_cleanup(const DisplayPrivacyBackend& backend) {
        const auto* tracked = dynamic_cast<const Tracked*>(&backend);
        return tracked ? tracked->observe() : DisplayCleanupObservation{};
    }
    Status status() const {
        // Even a stopped listener can collect confirmed guardian completion.
        // A concurrent active restore never delays UI/status polling.
        std::vector<std::shared_ptr<Entry>> pending;
        {
            std::lock_guard lock(state_->mutex);
            for (const auto& [id, entry] : state_->entries) if (entry->pending) pending.push_back(entry);
        }
        for (const auto& entry : pending) {
            std::unique_lock operation(entry->operation, std::try_to_lock);
            if (!operation.owns_lock()) continue;
            { std::lock_guard lock(state_->mutex); if (!entry->id) continue; }
            std::string detail;
            if (entry->backend->poll_restore(&detail)) record(state_, entry, true, detail);
            else if (!detail.empty()) {
                std::lock_guard lock(state_->mutex);
                if (entry->id) entry->error = detail;
                std::lock_guard result_lock(entry->result->mutex);
                entry->result->status.error = detail;
            }
        }
        std::lock_guard lock(state_->mutex);
        Status result; result.restored = state_->restored; result.skipped = state_->skipped;
        for (const auto& [id, entry] : state_->entries) if (entry->pending) {
            ++result.pending;
            if (result.error.empty()) result.error = entry->error;
        }
        return result;
    }
    void retry(bool force = false) {
        std::vector<std::shared_ptr<Entry>> departed;
        {
            std::lock_guard lock(state_->mutex);
            for (const auto& [id, entry] : state_->entries)
                if (entry->departed && (force || Clock::now() >= entry->due)) departed.push_back(entry);
        }
        for (const auto& entry : departed) {
            std::unique_lock operation(entry->operation, std::try_to_lock);
            if (!operation.owns_lock()) continue;
            {
                std::lock_guard lock(state_->mutex);
                if (!entry->id || !entry->departed) continue;
            }
            std::string error;
            record(state_, entry, false, "display topology recovery is in progress", true);
            const bool complete = entry->backend->restore_step(&error);
            record(state_, entry, complete, error);
        }
    }
private:
    std::shared_ptr<State> state_ = std::make_shared<State>();
};
} // namespace chast
