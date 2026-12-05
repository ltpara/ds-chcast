#pragma once

#include "chast/wallpaper.h"

#include <functional>
#include <mutex>
#include <utility>
#include <thread>

namespace chast {

// One baseline for concurrent desktop viewers. Result tokens retain a failed
// restore object, but no token alone counts as an active viewer lease.
class SharedWallpaper {
    struct State {
        std::mutex mutex, restore_mutex;
        std::unique_ptr<WallpaperRemoval> removal;
        size_t leases = 0;
        bool changed = false, restored = false, restoring = false, skipped = false, scheduled = false;
        uint64_t attempts = 0;
        std::string error;
    };
    struct Scope {
        bool released = false, required = false, finalized = false;
        WallpaperCleanupStatus final;
    };
    static bool try_restore(const std::shared_ptr<State>& state) {
        std::unique_lock restore_lock(state->restore_mutex, std::try_to_lock);
        if (!restore_lock.owns_lock()) return false;
        {
            std::lock_guard lock(state->mutex);
            if (state->restored || state->skipped) return true;
            if (state->leases != 0) return false;
            state->restoring = true;
            ++state->attempts;
        }
        std::string error;
        bool restored = false;
        bool skipped = false;
        try {
            restored = state->removal->restore(&error) && !state->removal->active();
            skipped = restored && state->removal->restore_skipped();
        } catch (...) { error = "wallpaper restoration raised an exception"; }
        std::lock_guard lock(state->mutex);
        state->restoring = false;
        state->restored = restored && !skipped;
        state->skipped = skipped;
        state->error = restored ? std::string{} : error.empty() ? "wallpaper restoration remains pending" : std::move(error);
        return restored;
    }
public:
    using Factory = std::function<std::unique_ptr<WallpaperRemoval>(std::string*)>;
    class Lease;
    class Observation {
    public:
        Observation() = default;
        WallpaperCleanupStatus status() const {
            if (!state_) return {};
            std::lock_guard lock(state_->mutex);
            if (scope_->finalized) return scope_->final;
            WallpaperCleanupStatus result;
            result.observed = true;
            result.lease_released = scope_->released;
            result.restoration_required = scope_->required;
            result.restored = state_->restored;
            result.external_change = scope_->required && state_->skipped;
            result.restoring = scope_->required && state_->restoring;
            result.restore_attempts = state_->attempts;
            if (scope_->required) result.error = state_->error;
            if (result.complete()) { scope_->finalized = true; scope_->final = result; }
            return result;
        }
        bool complete() const { return status().complete(); }
        bool retry() const {
            if (!state_) return false;
            { std::lock_guard lock(state_->mutex);
              if (!scope_->released || !scope_->required) return false; }
            return try_restore(state_);
        }
        bool schedule_retry() const {
            if (!state_) return false;
            { std::lock_guard lock(state_->mutex);
              if (!scope_->released || !scope_->required || state_->restored || state_->skipped || state_->scheduled) return false;
              state_->scheduled = true; }
            try {
                std::thread([state = state_] {
                    try_restore(state);
                    std::lock_guard lock(state->mutex); state->scheduled = false;
                }).detach();
                return true;
            } catch (...) {
                std::lock_guard lock(state_->mutex); state_->scheduled = false;
                state_->error = "could not start wallpaper restoration retry";
                return false;
            }
        }
    private:
        friend class SharedWallpaper;
        friend class Lease;
        Observation(std::shared_ptr<State> state, std::shared_ptr<Scope> scope)
            : state_(std::move(state)), scope_(std::move(scope)) {}
        std::shared_ptr<State> state_;
        std::shared_ptr<Scope> scope_;
    };
    class Lease final : public WallpaperRemoval {
    public:
        ~Lease() override { restore(nullptr); }
        bool active() const override {
            std::lock_guard lock(state_->mutex);
            return state_->changed && !state_->restored && !state_->skipped && (!scope_->released || scope_->required);
        }
        bool restore_skipped() const override {
            std::lock_guard lock(state_->mutex); return scope_->required && state_->skipped;
        }
        bool restore(std::string* error) override {
            bool needed = false;
            {
                std::lock_guard lock(state_->mutex);
                if (!scope_->released) {
                    scope_->released = true;
                    --state_->leases;
                    scope_->required = state_->leases == 0 && state_->changed;
                    needed = scope_->required;
                }
            }
            if (needed) try_restore(state_);
            const auto result = observe().status();
            if (error) *error = result.error;
            return result.complete();
        }
        Observation observe() const { return Observation(state_, scope_); }
    private:
        friend class SharedWallpaper;
        explicit Lease(std::shared_ptr<State> state) : state_(std::move(state)), scope_(std::make_shared<Scope>()) {}
        std::shared_ptr<State> state_;
        std::shared_ptr<Scope> scope_;
    };
    std::unique_ptr<Lease> acquire(Factory factory, std::string* error) {
        std::lock_guard pool_lock(mutex_);
        if (state_) {
            std::unique_lock lock(state_->mutex);
            if (state_->leases != 0) {
                auto lease = std::unique_ptr<Lease>(new Lease(state_));
                ++state_->leases;
                return lease;
            }
            if (!state_->restored && !state_->skipped) {
                if (error) *error = "previous wallpaper restoration is unresolved";
                return {};
            }
        }
        {
            auto removal = factory(error);
            if (!removal) return {};
            auto state = std::make_shared<State>();
            state->changed = removal->active();
            state->restored = !state->changed;
            state->removal = std::move(removal);
            state_ = std::move(state);
        }
        auto lease = std::unique_ptr<Lease>(new Lease(state_));
        { std::lock_guard lock(state_->mutex); ++state_->leases; }
        return lease;
    }
private:
    std::mutex mutex_;
    std::shared_ptr<State> state_;
};

} // namespace chast
