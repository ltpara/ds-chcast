#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include "chast/display_mode.h"
#include "chast/display_cleanup.h"

namespace chast {

// A listener retains failed restores after the owning viewer leaves. All mode
// owners and retries use the same lock, including ownership checks before save.
// No callback or media resource is retained with an abandoned mode.
class DisplayModeRecovery {
    using Clock = std::chrono::steady_clock;
    struct Entry {
        explicit Entry(std::shared_ptr<IDisplayModeBackend> backend) : change(std::move(backend)) {}
        DisplayModeChange change;
        bool departed = false;
        bool recovery_failed = false;
        Clock::time_point due{};
        std::string error;
        std::shared_ptr<detail::DisplayCleanupResult> result =
            std::make_shared<detail::DisplayCleanupResult>();
    };
    struct State {
        explicit State(std::shared_ptr<IDisplayModeBackend> value) : backend(std::move(value)) {}
        std::mutex mutex;
        std::shared_ptr<IDisplayModeBackend> backend;
        uint64_t next_id = 1;
        uint64_t restored = 0, skipped = 0;
        std::map<uint64_t, std::unique_ptr<Entry>> entries;
    };
    static void begin_restore(Entry& entry) {
        std::lock_guard lock(entry.result->mutex);
        entry.result->status.in_progress = true;
        ++entry.result->status.restore_attempts;
    }
    static void finish_restore(const std::shared_ptr<detail::DisplayCleanupResult>& result,
                               ModeRestore outcome, const std::string& error, bool released = false) {
        std::lock_guard lock(result->mutex);
        auto& status = result->status;
        status.in_progress = false;
        status.owner_released = status.owner_released || released;
        status.error = outcome == ModeRestore::Failed
            ? (error.empty() ? "display mode recovery remains pending" : error) : std::string{};
        if (outcome == ModeRestore::Restored) status.outcome = DisplayCleanupOutcome::Restored;
        else if (outcome == ModeRestore::Skipped) status.outcome = DisplayCleanupOutcome::PreservedExternal;
        else if (outcome == ModeRestore::Failed) status.outcome = DisplayCleanupOutcome::Failed;
        else if (status.outcome == DisplayCleanupOutcome::Unknown || status.outcome == DisplayCleanupOutcome::Failed)
            status.outcome = DisplayCleanupOutcome::Unchanged;
        if (outcome != ModeRestore::None) status.restoration_required = true;
    }
    static void observe_change(Entry& entry, bool had_active) {
        std::lock_guard lock(entry.result->mutex);
        auto& status = entry.result->status;
        if (entry.change.active()) {
            status.restoration_required = true;
            status.outcome = DisplayCleanupOutcome::Unknown;
        } else if (had_active) {
            status.outcome = DisplayCleanupOutcome::PreservedExternal;
            status.error.clear();
        }
    }
public:
    struct Status { size_t pending = 0; std::string error; uint64_t restored = 0, skipped = 0; };
    class Session {
    public:
        Session(std::shared_ptr<State> state, uint64_t id,
                std::shared_ptr<detail::DisplayCleanupResult> result)
            : state_(std::move(state)), id_(id), result_(std::move(result)) {}
        ~Session() { release(nullptr); }
        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;
        DisplayCleanupObservation observe() const { return DisplayCleanupObservation(result_); }
        bool active() const {
            std::lock_guard lock(state_->mutex);
            auto found = state_->entries.find(id_);
            return found != state_->entries.end() && found->second->change.active();
        }
        bool has_saved() const {
            std::lock_guard lock(state_->mutex);
            auto found = state_->entries.find(id_);
            return found != state_->entries.end() && found->second->change.has_saved();
        }
        bool targets(const DisplayInfo& display) const {
            std::lock_guard lock(state_->mutex);
            auto found = state_->entries.find(id_);
            return found != state_->entries.end() && found->second->change.targets(display);
        }
        bool save(const DisplayInfo& display, std::string* error, bool* busy) {
            std::lock_guard lock(state_->mutex);
            *busy = false;
            for (const auto& [id, entry] : state_->entries) {
                if (id != id_ && entry->change.has_saved() && entry->change.device_name() == display.device_name) {
                    *busy = true;
                    if (error) *error = "another connection owns this output's temporary mode or its recovery is pending";
                    return false;
                }
            }
            auto& entry = *state_->entries.at(id_);
            const bool had_active = entry.change.active();
            const bool saved = entry.change.save(display, error);
            observe_change(entry, had_active);
            if (had_active && !entry.change.active()) {
                ++state_->skipped;
                entry.recovery_failed = false; entry.error.clear();
            }
            return saved;
        }
        bool apply(const DisplayMode& mode, std::string* error, bool* changed) {
            std::lock_guard lock(state_->mutex);
            auto& entry = *state_->entries.at(id_);
            auto& change = entry.change;
            const bool had_active = change.active();
            const bool applied = change.apply(mode, error, changed);
            observe_change(entry, had_active);
            if (had_active && !change.active()) {
                ++state_->skipped;
                entry.error.clear(); entry.recovery_failed = false;
            }
            if (applied) { entry.error.clear(); entry.recovery_failed = false; }
            if (!applied && !change.active()) change.restore(nullptr);
            return applied;
        }
        ModeRestore restore(std::string* error) {
            std::lock_guard lock(state_->mutex);
            auto& entry = *state_->entries.at(id_);
            std::string detail;
            begin_restore(entry);
            const auto result = entry.change.restore(&detail);
            finish_restore(entry.result, result, detail);
            entry.recovery_failed = result == ModeRestore::Failed;
            if (result == ModeRestore::Restored) ++state_->restored;
            if (result == ModeRestore::Skipped) ++state_->skipped;
            entry.error = result == ModeRestore::Failed ? detail : std::string();
            if (error) *error = detail;
            return result;
        }
        ModeRestore release(std::string* error) {
            std::lock_guard lock(state_->mutex);
            const auto found = state_->entries.find(id_);
            if (!id_ || found == state_->entries.end()) return ModeRestore::None;
            auto& entry = *found->second;
            const auto observation = entry.result;
            begin_restore(entry);
            const auto result = entry.change.restore(&entry.error);
            const auto detail = entry.error;
            if (result == ModeRestore::Restored) ++state_->restored;
            if (result == ModeRestore::Skipped) ++state_->skipped;
            if (error) *error = entry.error;
            if (result == ModeRestore::Failed) {
                entry.departed = true;
                entry.due = Clock::now() + std::chrono::milliseconds(500);
            } else state_->entries.erase(found);
            id_ = 0;
            finish_restore(observation, result, detail, true);
            return result;
        }
    private:
        std::shared_ptr<State> state_;
        uint64_t id_;
        std::shared_ptr<detail::DisplayCleanupResult> result_;
    };

    explicit DisplayModeRecovery(std::shared_ptr<IDisplayModeBackend> backend)
        : state_(std::make_shared<State>(std::move(backend))) {}
    std::unique_ptr<Session> open() {
        std::lock_guard lock(state_->mutex);
        const auto id = state_->next_id++;
        auto entry = std::make_unique<Entry>(state_->backend);
        auto result = entry->result;
        result->status.resource = "display_mode";
        result->status.observed = true;
        result->status.recovery_id = id;
        state_->entries.emplace(id, std::move(entry));
        return std::make_unique<Session>(state_, id, std::move(result));
    }
    Status status() const {
        std::lock_guard lock(state_->mutex);
        Status result;
        result.restored = state_->restored; result.skipped = state_->skipped;
        for (const auto& [id, entry] : state_->entries) if (entry->departed || entry->recovery_failed) {
            ++result.pending;
            if (result.error.empty()) result.error = entry->error;
        }
        return result;
    }
    void retry(const std::function<void(const std::string&)>& log, bool force = false) {
        std::vector<std::string> messages;
        {
            std::lock_guard lock(state_->mutex);
            for (auto it = state_->entries.begin(); it != state_->entries.end();) {
                auto& entry = *it->second;
                if (!entry.departed || (!force && Clock::now() < entry.due)) { ++it; continue; }
                std::string error;
                const auto observation = entry.result;
                begin_restore(entry);
                const auto result = entry.change.restore(&error);
                if (result == ModeRestore::Failed) {
                    if (entry.error != error) messages.push_back("display mode recovery pending: " + error);
                    entry.error = error;
                    entry.due = Clock::now() + std::chrono::milliseconds(500);
                    ++it;
                } else {
                    if (result == ModeRestore::Restored) ++state_->restored;
                    if (result == ModeRestore::Skipped) ++state_->skipped;
                    messages.push_back(result == ModeRestore::Restored
                        ? "departed viewer's display mode restored"
                        : "departed viewer's display mode recovery released without overwriting external changes");
                    it = state_->entries.erase(it);
                }
                finish_restore(observation, result, error);
            }
        }
        for (const auto& message : messages) log(message);
    }
private:
    std::shared_ptr<State> state_;
};
} // namespace chast
