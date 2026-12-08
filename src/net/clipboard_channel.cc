#include "chast/clipboard_channel.h"
#include "chast/quic.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace chast {
class ClipboardFileChannel::Remote final : public ClipboardVirtualFiles {
public:
    Remote(uint64_t generation, std::vector<ClipboardFileEntry> entries)
        : generation(generation), entries_(std::move(entries)) {}
    const std::vector<ClipboardFileEntry>& entries() const override { return entries_; }
    bool Active() const override { return active_.load(); }
    bool ReadsPending() const { return active_reads_.load() != 0; }
    void Cancel() override {
        active_ = false;
        std::lock_guard lock(mutex_);
        waiting_.clear(); queued_.clear(); cv_.notify_all();
    }
    bool Read(size_t index, uint64_t offset, uint32_t length, std::vector<uint8_t>& bytes, std::string* error) override {
        struct ReadGuard {
            std::atomic<size_t>& count;
            explicit ReadGuard(std::atomic<size_t>& value) : count(value) { ++count; }
            ~ReadGuard() { --count; }
        } read_guard(active_reads_);
        bytes.clear();
        std::unique_lock lock(mutex_);
        auto fail = [&] { if (error) *error = "the remote clipboard read failed or was cancelled"; return false; };
        if (!Active() || index >= entries_.size() || entries_[index].directory || !length || length > kMaxClipboardFileRead ||
            offset > entries_[index].size || length > entries_[index].size - offset || waiting_.size() >= 8) return fail();
        auto pending = std::make_shared<Pending>();
        pending->request.generation = generation;
        pending->request.index = static_cast<uint32_t>(index);
        pending->request.offset = offset; pending->request.length = length;
        queued_.push_back(pending);
        waiting_.push_back(pending);
        const bool ready = cv_.wait_for(lock, std::chrono::seconds(20), [&] { return !Active() || pending->done; });
        if (!ready) { active_ = false; queued_.clear(); cv_.notify_all(); }
        std::erase(waiting_, pending);
        if (!Active() || !pending->done || !pending->response.ok || pending->response.bytes.size() != length) return fail();
        bytes = std::move(pending->response.bytes);
        return true;
    }
    bool Take(uint32_t id, ClipboardFileRead& request) {
        std::lock_guard lock(mutex_);
        if (!Active() || queued_.empty()) return false;
        auto pending = queued_.front(); queued_.pop_front();
        pending->request.request_id = id;
        request = pending->request;
        return true;
    }
    void Complete(ClipboardFileData response) {
        std::lock_guard lock(mutex_);
        if (!Active() || response.generation != generation) return;
        for (const auto& pending : waiting_) {
            if (pending->request.request_id == response.request_id && !pending->done) {
                pending->response = std::move(response); pending->done = true; cv_.notify_all(); break;
            }
        }
    }
    const uint64_t generation;
private:
    struct Pending { ClipboardFileRead request; ClipboardFileData response; bool done = false; };
    std::vector<ClipboardFileEntry> entries_;
    std::atomic<bool> active_{true};
    std::atomic<size_t> active_reads_{0};
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::shared_ptr<Pending>> queued_;
    std::vector<std::shared_ptr<Pending>> waiting_;
};

struct ClipboardFileChannel::State {
    struct Job { ClipboardFileRead request; std::shared_ptr<ClipboardVirtualFiles> source; uint64_t serial; };
    struct Done { ClipboardFileData response; std::shared_ptr<ClipboardVirtualFiles> source; };
    struct RetiredRemote { uint64_t serial; std::weak_ptr<Remote> remote; };
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Job> jobs;
    std::deque<Done> results;
    bool stopped = false;
    uint64_t next_serial = 0;
    uint64_t active_serial = 0;
    uint64_t cancelled_through = 0;
    uint64_t next_retired_remote = 0;
    std::vector<RetiredRemote> retired_remotes;
};

ClipboardFileChannel::ClipboardFileChannel() : state_(std::make_shared<State>()) {
    std::thread([state = state_] {
        std::unique_lock lock(state->mutex);
        for (;;) {
            state->cv.wait(lock, [&] { return state->stopped || !state->jobs.empty(); });
            if (state->stopped) return;
            auto job = std::move(state->jobs.front()); state->jobs.pop_front();
            state->active_serial = job.serial;
            lock.unlock();
            ClipboardFileData response{job.request.request_id, job.request.generation};
            try {
                response.ok = job.source->Active() && job.source->Read(job.request.index, job.request.offset,
                    job.request.length, response.bytes, nullptr) && job.source->Active();
            } catch (...) { response.ok = false; }
            if (!response.ok) response.bytes.clear();
            lock.lock();
            if (!state->stopped && job.serial > state->cancelled_through && state->results.size() < 8)
                state->results.push_back({std::move(response), std::move(job.source)});
            lock.unlock();
            job.source.reset();
            lock.lock();
            state->active_serial = 0;
            state->cv.notify_all();
        }
    }).detach();
}

ClipboardFileChannel::~ClipboardFileChannel() {
    ClearLocal(); CancelRemote();
    std::lock_guard lock(state_->mutex);
    state_->stopped = true; state_->jobs.clear(); state_->results.clear(); state_->cv.notify_all();
}

void ClipboardFileChannel::SetLocal(uint64_t generation, std::shared_ptr<ClipboardVirtualFiles> files) {
    ClearLocal(); local_generation_ = generation; local_ = std::move(files);
}
void ClipboardFileChannel::ClearLocal() {
    if (local_) local_->Cancel();
    local_.reset(); local_generation_ = 0;
    std::lock_guard lock(state_->mutex);
    state_->cancelled_through = state_->next_serial;
    state_->jobs.clear(); state_->results.clear();
}
void ClipboardFileChannel::CancelRemote() {
    {
        std::lock_guard lock(state_->mutex);
        std::erase_if(state_->retired_remotes, [](const auto& item) {
            const auto old = item.remote.lock(); return !old || !old->ReadsPending();
        });
    }
    if (remote_) {
        const auto retired = remote_;
        retired->Cancel();
        if (retired->generation > forget_through_generation_)
            forget_through_generation_ = retired->generation;
        if (retired->ReadsPending()) {
            std::lock_guard lock(state_->mutex);
            // A cancelled read may finish between the first check and this
            // lock. Keep only genuinely pending readers in the monotonic set.
            if (retired->ReadsPending()) {
                const uint64_t serial = ++state_->next_retired_remote;
                state_->retired_remotes.push_back({serial, retired});
            }
        }
    }
    remote_.reset();
}
ClipboardFileChannel::Cancellation ClipboardFileChannel::CancelAndObserve() {
    ClearLocal();
    CancelRemote();
    uint64_t local_through = 0;
    uint64_t remote_through = 0;
    {
        std::lock_guard lock(state_->mutex);
        local_through = state_->next_serial;
        remote_through = state_->next_retired_remote;
    }
    Cancellation result;
    result.pending_ = [state = std::weak_ptr<State>(state_), local_through, remote_through] {
        const auto current = state.lock();
        if (!current) return false;
        std::lock_guard lock(current->mutex);
        std::erase_if(current->retired_remotes, [](const auto& item) {
            const auto old = item.remote.lock(); return !old || !old->ReadsPending();
        });
        if (current->active_serial && current->active_serial <= local_through) return true;
        return std::any_of(current->retired_remotes.begin(), current->retired_remotes.end(),
            [remote_through](const auto& item) {
                const auto old = item.remote.lock();
                return item.serial <= remote_through && old && old->ReadsPending();
            });
    };
    return result;
}
std::shared_ptr<ClipboardVirtualFiles> ClipboardFileChannel::Receive(uint64_t generation,
                                                                   std::vector<ClipboardFileEntry> entries) {
    CancelRemote();
    if (!generation || encode_clipboard_file_list(entries).empty()) return {};
    remote_ = std::make_shared<Remote>(generation, std::move(entries));
    return remote_;
}

void ClipboardFileChannel::Poll(QuicSession& session, bool sending, bool receiving) {
    if (!sending) ClearLocal();
    if (!receiving || (remote_ && !remote_->Active())) CancelRemote();
    if (forget_through_generation_) {
        session.cancel_clipboard_file_reads_through(forget_through_generation_);
        forget_through_generation_ = 0;
    }
    ClipboardFileData response;
    while (session.take_clipboard_file_data(response)) if (remote_) remote_->Complete(std::move(response));
    if (remote_) {
        ClipboardFileRead request;
        while (remote_->Take(next_request_, request)) {
            if (++next_request_ == 0) ++next_request_;
            if (!session.request_clipboard_file(request).ok()) remote_->Complete({request.request_id, request.generation});
        }
    }
    ClipboardFileRead request;
    while (session.take_clipboard_file_read(request)) {
        bool queued = false;
        if (sending && local_ && local_->Active() && request.generation == local_generation_) {
            std::lock_guard lock(state_->mutex);
            if (state_->jobs.size() + state_->results.size() < 8) {
                state_->jobs.push_back({request, local_, ++state_->next_serial}); state_->cv.notify_one(); queued = true;
            }
        }
        if (!queued) (void)session.send_clipboard_file_data({request.request_id, request.generation});
    }
    std::deque<State::Done> ready;
    { std::lock_guard lock(state_->mutex); ready.swap(state_->results); }
    for (auto& item : ready) {
        if (!sending || item.source != local_ || !item.source->Active() || item.response.generation != local_generation_) {
            item.response.ok = false; item.response.bytes.clear();
        }
        (void)session.send_clipboard_file_data(item.response);
    }
}
}
