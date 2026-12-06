#pragma once

#include "chast/control_cleanup_wallpaper.h"

#include <functional>
#include <mutex>
#include <utility>
#include <thread>
#include <atomic>

namespace chast {

// One baseline for concurrent desktop viewers. Result tokens retain a failed
// restore object, but no token alone counts as an active viewer lease.
class SharedWallpaper {
public:
    struct DurableBaseline {
        std::shared_ptr<IObservedWallpaperRemoval> backend;
        std::shared_ptr<ControlCleanupWallpaperJournal> journal;
    };
private:
    struct State {
        std::mutex mutex, restore_mutex;
        std::shared_ptr<WallpaperRemoval> removal;
        std::shared_ptr<ControlCleanupWallpaperJournal> baseline;
        size_t leases = 0;
        uint64_t generation = 0;
        bool sharing_closed = false;
        bool changed = false, pending = false, restored = false, restoring = false, skipped = false, scheduled = false;
        uint64_t attempts = 0;
        std::string error;
    };
    struct Scope {
        bool released = false, required = false, finalized = false;
        WallpaperCleanupStatus final;
        std::shared_ptr<ControlCleanupWallpaperLeaseJournal> journal;
        std::mutex effects;
        std::atomic<bool> closed{false}, scheduled{false};
        bool acquired = false, acquisition_known = false, release_known = false;
        bool pending_effect = false, actual_return = false;
        uint64_t sequence = 0, before = 0, after = 0, generation = 0;
        std::string error;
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
    static bool schedule_restore(const std::shared_ptr<State>& state) {
        { std::lock_guard lock(state->mutex);
          if (state->leases || state->restored || state->skipped || state->scheduled) return false;
          state->scheduled = true; }
        try {
            std::thread([state] { try_restore(state); std::lock_guard lock(state->mutex); state->scheduled = false; }).detach();
            return true;
        } catch (...) { std::lock_guard lock(state->mutex); state->scheduled = false; state->error = "could not start original wallpaper restoration"; return false; }
    }
    class DurableOwner final : public IControlCleanupWallpaperLeaseOwner, public std::enable_shared_from_this<DurableOwner> {
        std::shared_ptr<State> state_;
        std::shared_ptr<Scope> scope_;
        void run() {
            std::unique_lock effects(scope_->effects, std::try_to_lock);
            if (!effects.owns_lock()) return;
            std::string error;
            bool pending, actual; uint64_t sequence, before, after, generation;
            { std::lock_guard lock(state_->mutex); pending = scope_->pending_effect; actual = scope_->actual_return;
              sequence = scope_->sequence; before = scope_->before; after = scope_->after; generation = scope_->generation; }
            if (pending) {
                if (actual) scope_->journal->observe_effect(sequence, before, after, generation, &error);
                else scope_->journal->not_submitted(sequence, &error);
            }
            if (!scope_->journal->recover(&error)) {
                std::lock_guard lock(state_->mutex); scope_->error = error; return;
            }
            {
                std::lock_guard lock(state_->mutex); scope_->pending_effect = false; scope_->error.clear(); scope_->acquisition_known = true;
                if (!scope_->acquired) { scope_->released = scope_->release_known = true; }
                else if (scope_->released) scope_->release_known = true;
            }
            bool release = false;
            { std::lock_guard lock(state_->mutex); release = scope_->acquired && !scope_->released; }
            if (release) {
                bool allowed = false;
                {
                    std::lock_guard lock(state_->mutex);
                    if (state_->generation == UINT64_MAX || !state_->leases) { scope_->error = "original wallpaper counter identity is exhausted or missing"; return; }
                    const auto previous = scope_->sequence;
                    scope_->before = state_->leases; scope_->generation = state_->generation + 1;
                    allowed = scope_->journal->prepare_effect(false, scope_->before, scope_->generation, scope_->sequence, &error);
                    scope_->pending_effect = scope_->sequence != previous; scope_->actual_return = false;
                    if (allowed) {
                        --state_->leases; ++state_->generation; scope_->after = state_->leases;
                        scope_->released = scope_->actual_return = true; scope_->required = state_->leases == 0 && state_->pending;
                    } else scope_->error = error;
                    sequence = scope_->sequence; before = scope_->before; after = scope_->after; generation = scope_->generation;
                }
                if (!allowed) { if (scope_->pending_effect) scope_->journal->not_submitted(sequence, &error); return; }
                if (!scope_->journal->observe_effect(sequence, before, after, generation, &error)) {
                    std::lock_guard lock(state_->mutex); scope_->error = error; return;
                }
                { std::lock_guard lock(state_->mutex); scope_->pending_effect = false; scope_->release_known = true; scope_->error.clear(); }
            }
            try_restore(state_);
            scope_->journal->complete_retirement(status(), &error);
        }
    public:
        DurableOwner(std::shared_ptr<State> state, std::shared_ptr<Scope> scope) : state_(std::move(state)), scope_(std::move(scope)) {}
        void close_admission() override { scope_->closed = true; }
        WallpaperLeaseCleanupStatus status() const override {
            WallpaperLeaseCleanupStatus result; result.lease_id = scope_->journal->lease_id();
            result.baseline_id = state_->baseline->object_id(); result.cleanup.observed = true;
            std::unique_lock lock(state_->mutex, std::try_to_lock);
            if (!lock.owns_lock()) { result.cleanup.cleanup_pending = true; return result; }
            result.effect_sequence = scope_->sequence; result.acquired = scope_->acquired;
            result.acquisition_known = scope_->acquisition_known; result.release_known = scope_->release_known;
            auto& cleanup = result.cleanup; cleanup.lease_released = scope_->released;
            cleanup.restoration_required = scope_->required && state_->changed; cleanup.restored = scope_->required && state_->changed && state_->restored;
            cleanup.external_change = scope_->required && state_->skipped; cleanup.restoring = scope_->required && state_->restoring;
            cleanup.restore_attempts = state_->attempts;
            cleanup.cleanup_pending = !scope_->acquisition_known || !scope_->release_known ||
                (scope_->required && !state_->restored && !state_->skipped);
            cleanup.error = scope_->error.empty() && scope_->required ? state_->error : scope_->error; return result;
        }
        WallpaperLeaseCleanupStatus cleanup() override {
            close_admission();
            if (!scope_->scheduled.exchange(true)) {
                try { std::thread([self = shared_from_this()] {
                    try { self->run(); } catch (...) {} // the original counters and cached return remain retained
                    self->scope_->scheduled = false;
                }).detach(); }
                catch (...) { scope_->scheduled = false; }
            }
            return status();
        }
        WallpaperObjectCleanupStatus poll_baseline_cleanup() override {
            schedule_restore(state_); return baseline_backend()->durable_status();
        }
        std::shared_ptr<IObservedWallpaperRemoval> baseline_backend() const override { return std::dynamic_pointer_cast<IObservedWallpaperRemoval>(state_->removal); }
        std::shared_ptr<ControlCleanupWallpaperJournal> baseline_journal() const override { return state_->baseline; }
        std::shared_ptr<ControlCleanupWallpaperLeaseJournal> lease_journal() const override { return scope_->journal; }
    };
public:
    using Factory = std::function<std::unique_ptr<WallpaperRemoval>(std::string*)>;
    class Lease;
    class Observation {
    public:
        Observation() = default;
        WallpaperCleanupStatus status() const {
            if (!state_) return {};
            if (owner_) return owner_->status().cleanup;
            std::lock_guard lock(state_->mutex);
            if (scope_->finalized) return scope_->final;
            WallpaperCleanupStatus result;
            result.observed = true;
            result.lease_released = scope_->released;
            result.restoration_required = scope_->required && state_->changed;
            result.restored = state_->changed && state_->restored;
            result.external_change = scope_->required && state_->skipped;
            result.restoring = scope_->required && state_->restoring;
            result.restore_attempts = state_->attempts;
            result.cleanup_pending = scope_->required && !state_->restored && !state_->skipped;
            if (scope_->required) result.error = state_->error;
            if (result.complete()) { scope_->finalized = true; scope_->final = result; }
            return result;
        }
        bool complete() const { return status().complete(); }
        WallpaperObjectCleanupStatus durable_status() const {
            if (!state_) return {};
            const auto backend = std::dynamic_pointer_cast<IObservedWallpaperRemoval>(state_->removal);
            return backend ? backend->durable_status() : WallpaperObjectCleanupStatus{};
        }
        bool retry() const {
            if (!state_) return false;
            if (owner_) return owner_->cleanup().complete();
            { std::lock_guard lock(state_->mutex);
              if (!scope_->released || !scope_->required) return false; }
            return try_restore(state_);
        }
        bool schedule_retry() const {
            if (!state_) return false;
            if (owner_) { owner_->cleanup(); return true; }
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
        Observation(std::shared_ptr<State> state, std::shared_ptr<Scope> scope, std::shared_ptr<IControlCleanupWallpaperLeaseOwner> owner = {})
            : state_(std::move(state)), scope_(std::move(scope)), owner_(std::move(owner)) {}
        std::shared_ptr<State> state_;
        std::shared_ptr<Scope> scope_;
        std::shared_ptr<IControlCleanupWallpaperLeaseOwner> owner_;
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
            if (owner_) {
                const auto result = owner_->cleanup();
                if (error) *error = result.cleanup.error.empty() && !result.complete() ? "wallpaper cleanup remains pending" : result.cleanup.error;
                return result.complete();
            }
            bool needed = false;
            {
                std::lock_guard lock(state_->mutex);
                if (!scope_->released) {
                    scope_->released = true;
                    --state_->leases;
                    scope_->required = state_->leases == 0 && state_->pending;
                    needed = scope_->required;
                }
            }
            if (needed) try_restore(state_);
            const auto result = observe().status();
            if (error) *error = result.error;
            return result.complete();
        }
        Observation observe() const { return Observation(state_, scope_, owner_); }
    private:
        friend class SharedWallpaper;
        explicit Lease(std::shared_ptr<State> state) : state_(std::move(state)), scope_(std::make_shared<Scope>()) {}
        Lease(std::shared_ptr<State> state, std::shared_ptr<Scope> scope, std::shared_ptr<IControlCleanupWallpaperLeaseOwner> owner)
            : state_(std::move(state)), scope_(std::move(scope)), owner_(std::move(owner)) {}
        std::shared_ptr<State> state_;
        std::shared_ptr<Scope> scope_;
        std::shared_ptr<IControlCleanupWallpaperLeaseOwner> owner_;
    };
    std::unique_ptr<Lease> acquire(Factory factory, std::string* error) {
        return acquire_shared([factory = std::move(factory)](std::string* out) {
            return std::shared_ptr<WallpaperRemoval>(factory(out));
        }, error, false);
    }
    using ObservedFactory = std::function<std::shared_ptr<IObservedWallpaperRemoval>(std::string*)>;
    std::unique_ptr<Lease> acquire_observed(ObservedFactory factory, std::string* error) {
        return acquire_shared([factory = std::move(factory)](std::string* out) {
            return std::static_pointer_cast<WallpaperRemoval>(factory(out));
        }, error, true);
    }
    using DurableFactory = std::function<DurableBaseline(std::string*)>;
    using RetainLease = std::function<bool(std::shared_ptr<IControlCleanupWallpaperLeaseOwner>)>;
    std::unique_ptr<Lease> acquire_durable(DurableFactory factory, std::shared_ptr<ControlCleanupWallpaperLeaseJournal> journal,
        RetainLease retain, std::string* error) {
        if (!journal || !retain) { if (error) *error = "wallpaper shared lease requires its original durable owner"; return {}; }
        std::lock_guard pool_lock(mutex_);
        bool fresh = !state_;
        if (state_) {
            std::lock_guard lock(state_->mutex);
            if (!state_->leases) {
                // A never-bound lease may leave the baseline on its separate
                // runner. Read its verified original outcome without an API.
                if (state_->baseline && state_->baseline->verified()) {
                    const auto backend = std::dynamic_pointer_cast<IObservedWallpaperRemoval>(state_->removal);
                    const auto original = backend->durable_status();
                    if (original.complete()) {
                        state_->restored = !original.external_change; state_->skipped = original.external_change; state_->error.clear();
                    }
                }
                if (!state_->restored && !state_->skipped) { if (error) *error = "previous wallpaper restoration is unresolved"; return {}; }
                fresh = true;
            } else if (!state_->baseline || state_->sharing_closed) {
                if (error) *error = "wallpaper baseline has no available durable sharing authority"; return {};
            }
        }
        if (fresh) {
            auto baseline = factory(error); if (!baseline.backend || !baseline.journal) return {};
            if (baseline.backend->durable_status().object_id != baseline.journal->object_id()) {
                if (error) *error = "wallpaper factory baseline identity does not match its retained journal"; return {};
            }
            auto state = std::make_shared<State>(); state->removal = std::move(baseline.backend); state->baseline = std::move(baseline.journal);
            state->changed = state->removal->active(); state->pending = state->removal->cleanup_pending(); state->restored = !state->pending; state_ = std::move(state);
        }
        auto scope = std::make_shared<Scope>(); scope->journal = std::move(journal);
        auto owner = std::make_shared<DurableOwner>(state_, scope);
        auto lease = std::unique_ptr<Lease>(new Lease(state_, scope, owner));
        std::unique_lock effects(scope->effects);
        bool retained = false; try { retained = retain(owner); } catch (...) {}
        if (!retained) { scope->closed = true; if (error) *error = "original wallpaper lease retention was not acknowledged"; return lease; }
        if (!scope->journal->publish_preparation(state_->baseline, error)) {
            std::lock_guard lock(state_->mutex); state_->sharing_closed = true; scope->error = error ? *error : "lease preparation failed"; return lease;
        }
        bool allowed = false;
        {
            std::lock_guard lock(state_->mutex);
            scope->before = state_->leases; scope->generation = state_->generation + 1;
            allowed = state_->generation != UINT64_MAX && scope->journal->prepare_effect(true, scope->before, scope->generation, scope->sequence, error);
            scope->pending_effect = scope->sequence != 0;
            if (scope->closed || owner->baseline_backend()->durable_status().ordinary_closed) allowed = false;
            if (allowed) {
                ++state_->leases; ++state_->generation; scope->after = state_->leases; scope->acquired = scope->actual_return = true;
            } else { state_->sharing_closed = true; scope->error = error ? *error : "lease acquisition was not authorized"; }
        }
        if (!allowed) { if (scope->sequence) scope->journal->not_submitted(scope->sequence, error); return lease; }
        const auto saved = scope->journal->observe_effect(scope->sequence, scope->before, scope->after, scope->generation, error);
        { std::lock_guard lock(state_->mutex); scope->acquisition_known = saved; scope->pending_effect = !saved;
          if (!saved) { state_->sharing_closed = true; scope->error = error ? *error : "original lease acquisition result was not saved"; } }
        return lease;
    }
private:
    std::unique_ptr<Lease> acquire_shared(std::function<std::shared_ptr<WallpaperRemoval>(std::string*)> factory,
        std::string* error, bool durable) {
        std::lock_guard pool_lock(mutex_);
        if (state_) {
            if (state_->baseline) {
                if (error) *error = "wallpaper durable membership requires its original lease journal"; return {};
            }
            std::unique_lock lock(state_->mutex);
            if (state_->leases != 0) {
                if (state_->baseline) {
                    if (error) *error = "wallpaper durable membership requires its original lease journal"; return {};
                }
                const bool observed = static_cast<bool>(std::dynamic_pointer_cast<IObservedWallpaperRemoval>(state_->removal));
                if (observed != durable) {
                    if (error) *error = "wallpaper lease cannot switch between legacy and durable baseline owners";
                    return {};
                }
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
            state->pending = removal->cleanup_pending();
            state->restored = !state->pending;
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
