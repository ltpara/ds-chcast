#pragma once
#include "chast/block_input.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace chast {

// BlockInput(FALSE) must run on the thread that called BlockInput(TRUE).
// Keep that thread independently of the viewer worker until release succeeds.
class BlockInputOwner {
    struct Reply { bool ok = false; std::string error; };
    struct Request { bool block; std::promise<Reply> reply; };
    struct State {
        std::mutex mutex;
        std::condition_variable wake;
        std::deque<std::shared_ptr<Request>> requests;
        std::function<bool(bool, std::string*)> action;
        bool stopping = false, active = false, release_pending = false, calling = false;
        std::chrono::steady_clock::time_point retry_at{};
    };
public:
    static std::shared_ptr<BlockInputOwner> create_observed(BlockInputObserver, std::string*,
        BlockInputApiProvider = {}, BlockInputThreadProvider = {});
    explicit BlockInputOwner(std::function<bool(bool, std::string*)> action)
        : state_(std::make_shared<State>()) {
        state_->action = std::move(action);
        worker_ = std::thread([state = state_] {
            std::unique_lock lock(state->mutex);
            for (;;) {
                if (state->requests.empty() && !state->stopping) {
                    if (state->release_pending)
                        state->wake.wait_until(lock, state->retry_at,
                            [&] { return state->stopping || !state->requests.empty(); });
                    else
                        state->wake.wait(lock,
                            [&] { return state->stopping || !state->requests.empty() || state->release_pending; });
                }
                const bool stopping = state->stopping;
                std::shared_ptr<Request> request;
                if (!state->requests.empty()) {
                    request = std::move(state->requests.front());
                    state->requests.pop_front();
                }
                const bool block = request && request->block;
                if (!request && !state->release_pending && !(stopping && state->active)) {
                    if (stopping) break;
                    continue;
                }
                const bool already_released = !block && !state->active;
                state->calling = true;
                lock.unlock();
                Reply result;
                try {
                    result.ok = already_released || state->action(block, &result.error);
                } catch (...) {
                    result.error = "input block backend failed";
                }
                lock.lock();
                state->calling = false;
                if (result.ok) {
                    state->active = block;
                    state->release_pending = false;
                    result.error.clear();
                } else if (!block && state->active) {
                    state->release_pending = true;
                    state->retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                    if (result.error.empty()) result.error = "local input release failed";
                }
                if (request) request->reply.set_value(std::move(result));
                if (stopping && state->requests.empty()) break;
            }
        });
    }
    ~BlockInputOwner() {
        if (durable_) return;
        { std::lock_guard lock(state_->mutex); state_->stopping = true; }
        state_->wake.notify_one();
        if (worker_.joinable()) worker_.join();
    }
    BlockInputOwner(const BlockInputOwner&) = delete;
    BlockInputOwner& operator=(const BlockInputOwner&) = delete;

    bool change(bool block, std::string* error) {
        if (durable_) return durable_->change(block, error);
        auto request = std::make_shared<Request>();
        request->block = block;
        auto reply = request->reply.get_future();
        {
            std::lock_guard lock(state_->mutex);
            if (state_->stopping) {
                if (error) *error = "input block owner is stopping";
                return false;
            }
            state_->requests.push_back(std::move(request));
        }
        state_->wake.notify_one();
        const auto result = reply.get();
        if (error) *error = result.error;
        return result.ok;
    }
    bool released() const {
        if (durable_) return durable_->released();
        std::lock_guard lock(state_->mutex);
        return !state_->active && !state_->release_pending && !state_->calling && state_->requests.empty();
    }
    bool observed() const { return durable_ != nullptr; }
    BlockInputCleanupStatus durable_status() const { return durable_ ? durable_->status() : BlockInputCleanupStatus{}; }
    BlockInputCleanupStatus durable_cleanup() { return durable_ ? durable_->cleanup() : BlockInputCleanupStatus{}; }
private:
    explicit BlockInputOwner(std::shared_ptr<IObservedBlockInput> backend) : durable_(std::move(backend)) {}
    std::shared_ptr<IObservedBlockInput> durable_;
    std::shared_ptr<State> state_;
    std::thread worker_;
};
} // namespace chast
