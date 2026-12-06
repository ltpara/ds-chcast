#define NOMINMAX
#include "../host/block_input_owner.h"
#include <windows.h>
#include <algorithm>
#include <optional>

namespace chast {
namespace {
bool named(HANDLE object, std::string& value) {
    DWORD size = 0; GetUserObjectInformationW(object, UOI_NAME, nullptr, 0, &size);
    if (!object || size < sizeof(wchar_t) || size > 32768 || size % sizeof(wchar_t)) return false;
    std::wstring wide(size / sizeof(wchar_t), L'\0');
    if (!GetUserObjectInformationW(object, UOI_NAME, wide.data(), size, &size)) return false;
    const auto end = std::find(wide.begin(), wide.end(), L'\0');
    if (end == wide.end() || end == wide.begin()) return false;
    const int count = static_cast<int>(end - wide.begin());
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), count, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0 || bytes > 1024) return false;
    value.resize(bytes);
    return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), count, value.data(), bytes, nullptr, nullptr) == bytes;
}
class ObservedBlockInput final : public IObservedBlockInput {
    struct Reply { bool ok = false; std::string error; };
    struct Request { bool block = false; std::promise<Reply> result; };
    BlockInputObserver observer_;
    BlockInputApiProvider api_;
    BlockInputThreadProvider thread_provider_;
    mutable std::mutex mutex_;
    std::mutex join_mutex_;
    std::condition_variable wake_;
    std::deque<std::shared_ptr<Request>> requests_;
    std::thread worker_;
    BlockInputThreadContext original_;
    uint64_t sequence_ = 0;
    bool closed_ = false, stopping_ = false, active_ = false, unknown_ = false;
    bool observer_failed_ = false, calling_ = false, finished_ = false, joined_ = false;
    bool starting_ = false, started_ = false;
    std::string error_;
    std::optional<BlockInputIntent> unsent_;
    std::optional<BlockInputResult> unsaved_;
    std::chrono::steady_clock::time_point retry_at_{};

    bool recover() {
        std::optional<BlockInputIntent> unsent; std::optional<BlockInputResult> unsaved; uint64_t sequence;
        { std::lock_guard lock(mutex_); if (unknown_) return false; unsent = unsent_; unsaved = unsaved_; sequence = sequence_; }
        bool known = false;
        try { if (unsent) observer_.not_submitted(*unsent); } catch (...) {}
        try { if (unsaved) observer_.complete(*unsaved); } catch (...) {}
        try { known = observer_.recover_cleanup(sequence); } catch (...) {}
        std::lock_guard lock(mutex_); observer_failed_ = !known;
        if (known) { unsent_.reset(); unsaved_.reset(); error_.clear(); }
        else error_ = "original input-block API outcome is not reconciled";
        return known;
    }
    Reply execute(bool block, bool cleanup) {
        Reply reply; BlockInputIntent intent;
        {
            std::lock_guard lock(mutex_);
            if ((block && closed_) || unknown_ || observer_failed_ || sequence_ == UINT64_MAX) {
                reply.error = error_.empty() ? "input-block API admission is closed" : error_; return reply;
            }
            if (block == active_) { reply.ok = true; return reply; }
            intent = {observer_.object_id, original_, ++sequence_, block, cleanup};
        }
        bool allowed = false; BlockInputThreadContext current; std::string local;
        try { allowed = thread_provider_(current, &local) && current == intent.thread && observer_.prepare(intent); } catch (...) {}
        { std::lock_guard lock(mutex_); if (!cleanup && closed_) allowed = false; }
        if (!allowed) {
            { std::lock_guard lock(mutex_); closed_ = observer_failed_ = true; unsent_ = intent; error_ = "input-block intent was not durably authorized"; reply.error = error_; }
            try { observer_.not_submitted(intent); } catch (...) {}
            return reply;
        }
        BlockInputApiReturn raw;
        try {
            if (api_) raw = api_(intent);
            else { SetLastError(ERROR_SUCCESS); const BOOL result = BlockInput(block ? TRUE : FALSE);
                raw.value = static_cast<uint32_t>(result); raw.last_error = result ? ERROR_SUCCESS : GetLastError(); }
        } catch (...) {
            std::lock_guard lock(mutex_); unknown_ = closed_ = true;
            error_ = reply.error = "original input-block backend did not return an API outcome"; return reply;
        }
        const BlockInputResult result{intent.sequence, raw.value, raw.last_error, raw.value != 0};
        { std::lock_guard lock(mutex_); if (result.succeeded) active_ = block; unsaved_ = result; }
        bool saved = false; try { saved = observer_.complete(result); } catch (...) {}
        { std::lock_guard lock(mutex_);
          if (saved) unsaved_.reset(); else closed_ = observer_failed_ = true;
          if (!result.succeeded && !block && active_) closed_ = true;
          reply.ok = result.succeeded && saved;
          if (!reply.ok) reply.error = saved ? (raw.error.empty() ? "BlockInput failed (error " + std::to_string(raw.last_error) + ")" : raw.error)
              : "original input-block API result was not durably saved";
          error_ = reply.error; }
        return reply;
    }
public:
    ObservedBlockInput(BlockInputObserver observer, BlockInputApiProvider api, BlockInputThreadProvider thread)
        : observer_(std::move(observer)), api_(std::move(api)), thread_provider_(std::move(thread)) {
        if (!thread_provider_) thread_provider_ = capture_block_input_thread;
    }
    ~ObservedBlockInput() override {
        { std::lock_guard lock(mutex_); stopping_ = closed_ = true; }
        wake_.notify_all();
        std::lock_guard join(join_mutex_); if (worker_.joinable()) worker_.join();
    }
    void start(std::string* error) {
        { std::lock_guard lock(mutex_);
          if (closed_ || stopping_ || finished_ || starting_ || started_) {
              if (error) *error = "input-block owner retired before its thread could start"; return;
          }
          starting_ = true; }
        std::promise<std::string> prepared; auto reply = prepared.get_future();
        worker_ = std::thread([this, prepared = std::move(prepared)]() mutable {
            BlockInputThreadContext origin; std::string failure; bool ready = false;
            try { if (thread_provider_(origin, &failure)) {
                { std::lock_guard lock(mutex_); original_ = origin; }
                ready = observer_.prepare_owner(origin);
            } } catch (...) {}
            { std::lock_guard lock(mutex_); if (!ready) { closed_ = observer_failed_ = true;
                error_ = failure.empty() ? "input-block owner preparation was not durably authorized" : failure; failure = error_; } }
            prepared.set_value(failure);
            std::unique_lock lock(mutex_);
            for (;;) {
                if (requests_.empty()) {
                    if (closed_) wake_.wait_until(lock, retry_at_, [&] { return stopping_ || !requests_.empty(); });
                    else wake_.wait(lock, [&] { return stopping_ || closed_ || !requests_.empty(); });
                }
                std::shared_ptr<Request> request;
                if (!requests_.empty()) { request = std::move(requests_.front()); requests_.pop_front(); }
                const bool retirement = closed_; calling_ = true; lock.unlock();
                Reply result;
                try {
                    if (retirement) {
                        if (recover()) result = execute(false, true);
                        else result.error = "original input-block cleanup remains unknown";
                    } else if (request) result = execute(request->block, false);
                } catch (...) { std::lock_guard guard(mutex_); unknown_ = closed_ = true;
                    error_ = result.error = "input-block owner lost its original state"; }
                lock.lock(); calling_ = false;
                if (request) {
                    if (retirement && request->block) { result.ok = false; result.error = "input-block owner is retiring"; }
                    request->result.set_value(std::move(result));
                }
                if (stopping_ || (closed_ && !unknown_ && !observer_failed_ && !active_ && requests_.empty())) {
                    finished_ = true; break;
                }
                retry_at_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            }
        });
        { std::lock_guard lock(mutex_); started_ = true; starting_ = false; }
        const auto failure = reply.get(); if (error) *error = failure;
    }
    void cancel_start() {
        { std::lock_guard lock(mutex_); starting_ = false; closed_ = observer_failed_ = true;
            error_ = "input-block owning thread did not start before any API"; }
        wake_.notify_all();
    }
    bool change(bool block, std::string* error) override {
        auto request = std::make_shared<Request>(); request->block = block; auto result = request->result.get_future();
        { std::lock_guard lock(mutex_);
          if (!started_ || finished_ || stopping_ || (block && closed_)) {
              if (error) *error = error_.empty() ? "input-block owner is retiring" : error_; return !block && finished_ && !active_ && !unknown_ && !observer_failed_;
          }
          requests_.push_back(std::move(request)); }
        wake_.notify_all(); const auto reply = result.get(); if (error) *error = reply.error; return reply.ok;
    }
    bool released() const override { const auto s = status(); return s.effects_known && !s.active && !s.calling && !s.queued; }
    BlockInputCleanupStatus status() const override {
        std::lock_guard lock(mutex_);
        return {true, closed_, active_, !unknown_ && !observer_failed_, calling_, finished_, joined_, requests_.size(),
            observer_.object_id, error_, original_, sequence_};
    }
    BlockInputCleanupStatus cleanup() override {
        bool finished, never_started;
        { std::lock_guard lock(mutex_); closed_ = true; never_started = !starting_ && !started_;
            if (never_started) finished_ = joined_ = true; finished = finished_; }
        wake_.notify_all();
        if (never_started) recover(); // exact original evidence that no thread/API was started
        if (finished) { std::lock_guard join(join_mutex_); if (worker_.joinable()) worker_.join();
            std::lock_guard lock(mutex_); joined_ = true; }
        return status();
    }
};
}
bool capture_block_input_thread(BlockInputThreadContext& out, std::string* error) {
    if (error) error->clear(); out = {};
    FILETIME created{}, exited{}, kernel{}, user{};
    out.thread_id = GetCurrentThreadId();
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user) ||
        !named(GetProcessWindowStation(), out.window_station) || !named(GetThreadDesktop(out.thread_id), out.desktop)) {
        if (error) *error = "cannot capture original input-block thread/desktop identity"; out = {}; return false;
    }
    out.thread_created = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
    return out.thread_created != 0;
}
std::shared_ptr<BlockInputOwner> BlockInputOwner::create_observed(BlockInputObserver observer, std::string* error,
    BlockInputApiProvider api, BlockInputThreadProvider thread) {
    if (error) error->clear();
    if (observer.object_id.empty() || !observer.retain_original || !observer.prepare_owner || !observer.prepare ||
        !observer.not_submitted || !observer.complete || !observer.recover_cleanup) {
        if (error) *error = "input-block owner requires a complete durable observer"; return {};
    }
    auto retain = observer.retain_original;
    auto backend = std::make_shared<ObservedBlockInput>(std::move(observer), std::move(api), std::move(thread));
    auto owner = std::shared_ptr<BlockInputOwner>(new BlockInputOwner(backend));
    bool retained = false; try { retained = retain(owner); } catch (...) {}
    if (!retained) { if (error) *error = "input-block owner was not retained before its thread started"; return {}; }
    try { backend->start(error); } catch (...) { backend->cancel_start();
        if (error) *error = "input-block owning thread could not start; original owner remains retained"; }
    return owner;
}
}
