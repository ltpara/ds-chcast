#include "portable_helper_manager_task.h"

#include "chast/security.h"

#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <exception>
#include <limits>
#include <thread>
#include <utility>

namespace chast::host {
namespace {

bool next_manager_request_id(std::atomic<uint64_t>& next, uint64_t* request_id,
                             std::string* error) {
  if (request_id == nullptr) {
    if (error != nullptr) *error = "missing elevated-manager request ID output";
    return false;
  }
  uint64_t current = next.load(std::memory_order_relaxed);
  while (current != 0) {
    const uint64_t following = current ==
            (std::numeric_limits<uint64_t>::max)()
        ? 0 : current + 1;
    if (next.compare_exchange_weak(current, following,
                                   std::memory_order_relaxed,
                                   std::memory_order_relaxed)) {
      *request_id = current;
      return true;
    }
  }
  if (error != nullptr) *error = "elevated-manager request ID space is exhausted";
  return false;
}

}  // namespace

struct PortableHelperElevatedManagerTask::State {
  enum class Phase { Starting, Ready, Failed, Cancelled };

  mutable std::mutex mutex;
  std::mutex session_mutex;
  Phase phase = Phase::Starting;
  bool cancellation_requested = false;
  bool cleanup_scheduled = false;
  bool startup_finished = false;
  std::atomic<uint64_t> active_calls{0};
  std::shared_ptr<PortableHelperManagerLifecycle> lifecycle =
      std::make_shared<PortableHelperManagerLifecycle>();
  std::string reason;
  std::string cleanup_reason;
  std::shared_ptr<PortableHelperElevatedManagerSession> session;
  LifecycleNotice lifecycle_notice;
  std::atomic<uint64_t> next_request_id{1};
};

PortableHelperElevatedManagerTask::PortableHelperElevatedManagerTask(
    std::shared_ptr<State> state)
    : state_(std::move(state)) {}

std::shared_ptr<PortableHelperElevatedManagerTask>
PortableHelperElevatedManagerTask::Start(
    PortableHelperLocalApprovalReceipt&& approval, uint32_t timeout_ms,
    PortableHelperElevatedManagerSession::Revalidate revalidate,
    std::string* error,
    PortableHelperElevatedManagerSession::Launcher launcher,
    LifecycleNotice lifecycle_notice) {
  if (error != nullptr) error->clear();
  if (timeout_ms == 0 || !revalidate || !approval) {
    if (error != nullptr)
      *error = "elevated-manager task requires an approved receipt, revalidator and timeout";
    return {};
  }

  auto state = std::make_shared<State>();
  state->lifecycle_notice = std::move(lifecycle_notice);
  try {
    uint64_t seed = 0;
    if (!chast::secure_random(reinterpret_cast<uint8_t*>(&seed), sizeof(seed)) ||
        seed == 0) {
      if (error != nullptr)
        *error = "cannot initialize elevated-manager task request IDs";
      return {};
    }
    state->next_request_id.store(seed, std::memory_order_relaxed);
    auto task = std::shared_ptr<PortableHelperElevatedManagerTask>(
        new PortableHelperElevatedManagerTask(state));
    auto process_notice = state->lifecycle_notice;
    std::thread worker(
        [state, approval = std::move(approval), timeout_ms,
         revalidate = std::move(revalidate), launcher = std::move(launcher),
         process_notice = std::move(process_notice)]() mutable {
          struct Completion {
            std::shared_ptr<State> state;
            ~Completion() { std::lock_guard lock(state->mutex); state->startup_finished = true; }
          } completion{state};
          std::unique_ptr<PortableHelperElevatedManagerSession> started;
          std::string start_error;
          bool succeeded = false;
          try {
            // The retained session owns this callback. A strong State capture
            // would form State -> session -> callback -> State, leaking both
            // the session and its process handle when Stop fails.
            auto guarded_revalidate = [weak_state = std::weak_ptr<State>(state),
                                       revalidate](std::string* live_error) {
              const auto live_state = weak_state.lock();
              if (!live_state) {
                if (live_error != nullptr)
                  *live_error = "the approved viewer task has ended";
                return false;
              }
              {
                std::lock_guard lock(live_state->mutex);
                if (live_state->cancellation_requested) {
                  if (live_error != nullptr)
                    *live_error = "the approved viewer request was cancelled";
                  return false;
                }
              }
              return revalidate(live_error);
            };
            succeeded = PortableHelperElevatedManagerSession::Start(
                std::move(approval), timeout_ms, std::move(guarded_revalidate),
                &started, &start_error, std::move(launcher),
                std::move(process_notice), state->lifecycle);
          } catch (const std::exception& failure) {
            start_error = failure.what();
          } catch (...) {
            start_error = "elevated-manager startup raised an exception";
          }

          std::shared_ptr<PortableHelperElevatedManagerSession> retained;
          if (succeeded && started) {
            try {
              retained = std::shared_ptr<PortableHelperElevatedManagerSession>(
                  std::move(started));
            } catch (...) {
              start_error = "cannot retain the elevated-manager session";
              succeeded = false;
            }
          }

          bool cancel_after_start = false;
          {
            std::lock_guard lock(state->mutex);
            cancel_after_start = state->cancellation_requested;
            if (cancel_after_start) {
              state->phase = State::Phase::Cancelled;
              if (state->reason.empty())
                state->reason = "the approved viewer request was cancelled";
            } else if (succeeded && retained && retained->ready()) {
              state->session = retained;
              state->phase = State::Phase::Ready;
              state->reason.clear();
            } else {
              state->phase = State::Phase::Failed;
              state->reason = start_error.empty()
                  ? "elevated helper manager did not become ready"
                  : std::move(start_error);
            }
          }

          if (cancel_after_start && retained) {
            std::lock_guard session_lock(state->session_mutex);
            uint64_t request_id = 0;
            std::string stop_error;
            if (!next_manager_request_id(state->next_request_id, &request_id,
                                         &stop_error) ||
                !retained->Stop(request_id, 10000, &stop_error)) {
              report_cleanup_pending(state, stop_error);
              std::lock_guard lock(state->mutex);
              state->session = std::move(retained);
            }
          }
        });
    worker.detach();
    return task;
  } catch (const std::exception& failure) {
    if (error != nullptr) *error = failure.what();
  } catch (...) {
    if (error != nullptr) *error = "cannot start the elevated-manager worker thread";
  }
  return {};
}

PortableHelperElevatedManagerTask::~PortableHelperElevatedManagerTask() {
  cancel();
}

chast::ElevationState PortableHelperElevatedManagerTask::poll() {
  std::shared_ptr<PortableHelperElevatedManagerSession> session;
  chast::ElevationState result;
  {
    std::lock_guard lock(state_->mutex);
    session = state_->session;
    result.reason = state_->reason;
    if (!state_->cleanup_reason.empty()) {
      if (!result.reason.empty()) result.reason += "; ";
      result.reason += state_->cleanup_reason;
    }
    switch (state_->phase) {
      case State::Phase::Starting:
        result.code = chast::ElevationCode::Pending;
        break;
      case State::Phase::Ready:
        result.code = chast::ElevationCode::HelperReady;
        break;
      case State::Phase::Failed:
        result.code = chast::ElevationCode::Failed;
        break;
      case State::Phase::Cancelled:
        result.code = chast::ElevationCode::Cancelled;
        break;
    }
  }
  if (result.code == chast::ElevationCode::HelperReady) {
    bool session_ready = false;
    if (session) {
      std::unique_lock session_lock(state_->session_mutex, std::try_to_lock);
      // CaptureFrame may be waiting on a bounded worker RPC. Polling the UI or
      // host loop must not wait behind that call; the RPC validates manager
      // identity itself and a later poll will observe an exited manager.
      if (!session_lock.owns_lock()) return result;
      session_ready = session->ready();
    }
    if (!session_ready) {
      std::lock_guard lock(state_->mutex);
      if (state_->phase == State::Phase::Ready && state_->session == session) {
        state_->phase = State::Phase::Failed;
        state_->reason = "elevated helper manager exited or lost authorization";
        result.code = chast::ElevationCode::Failed;
        result.reason = state_->reason;
      }
    }
  }
  return result;
}

void PortableHelperElevatedManagerTask::commit() {}

chast::ElevationCleanupStatus PortableHelperElevatedManagerTask::cleanup_status() const {
  chast::ElevationCleanupStatus result;
  result.supported = true;
  bool cleanup_scheduled;
  {
    std::lock_guard lock(state_->mutex);
    result.cancellation_requested = state_->cancellation_requested;
    result.startup_finished = state_->startup_finished;
    cleanup_scheduled = state_->cleanup_scheduled;
  }
  result.calls_drained = !cleanup_scheduled && state_->active_calls.load() == 0;
  {
    std::lock_guard lock(state_->lifecycle->mutex);
    const auto& life = *state_->lifecycle;
    const bool no_manager = !life.manager_launched && (!life.launch_attempted || life.launch_returned);
    result.no_external_effects = !life.grant_delivery_attempted && (no_manager || life.process_exited);
    result.cleanup_acknowledged = life.stop_acknowledged;
    result.process_exit_observed = life.process_exited;
    result.error = life.error;
    if (result.startup_finished && result.cancellation_requested && !result.no_external_effects &&
        life.process_exited && !life.stop_acknowledged && result.error.empty())
      result.error = "manager exited without a correlated helper cleanup acknowledgement";
  }
  return result;
}

void PortableHelperElevatedManagerTask::cancel() {
  bool terminal_exit_failure;
  {
    std::lock_guard lock(state_->lifecycle->mutex);
    const auto& life = *state_->lifecycle;
    terminal_exit_failure = life.process_exited &&
        (!life.stop_acknowledged || !life.error.empty());
  }
  bool schedule_cleanup = false;
  {
    std::lock_guard lock(state_->mutex);
    state_->cancellation_requested = true;
    if (state_->phase == State::Phase::Starting ||
        state_->phase == State::Phase::Ready)
      state_->phase = State::Phase::Cancelled;
    if (state_->reason.empty())
      state_->reason = "the approved viewer request was cancelled";
    if (state_->session && !state_->cleanup_scheduled && !terminal_exit_failure) {
      state_->cleanup_scheduled = true;
      schedule_cleanup = true;
    }
  }
  if (!schedule_cleanup) return;

  // CaptureFrame holds session_mutex while it waits for a bounded manager
  // RPC. Cancellation is called from the viewer/control lifecycle path, so do
  // not make that path wait for capture or Stop; the cleanup worker will
  // serialize behind the in-flight RPC and still require Stop ACK + process
  // exit before releasing the session.
  try {
    std::thread([state = state_] { stop_session(state); }).detach();
  } catch (...) {
    {
      std::lock_guard lock(state_->mutex);
      state_->cleanup_scheduled = false;
    }
    report_cleanup_pending(state_, "helper cleanup worker could not start");
    // Thread creation failure is the last-resort path: attempt bounded cleanup
    // synchronously rather than abandon an elevated manager without a stop.
    stop_session(state_);
  }
}

bool PortableHelperElevatedManagerTask::ready() const {
  std::shared_ptr<PortableHelperElevatedManagerSession> session;
  {
    std::lock_guard lock(state_->mutex);
    if (state_->phase != State::Phase::Ready || state_->cancellation_requested)
      return false;
    session = state_->session;
  }
  if (!session) return false;
  std::unique_lock session_lock(state_->session_mutex, std::try_to_lock);
  if (!session_lock.owns_lock()) {
    std::lock_guard lock(state_->mutex);
    return state_->phase == State::Phase::Ready &&
        !state_->cancellation_requested && state_->session == session;
  }
  {
    std::lock_guard lock(state_->mutex);
    return state_->phase == State::Phase::Ready &&
        !state_->cancellation_requested && state_->session == session &&
        session->ready();
  }
}

bool PortableHelperElevatedManagerTask::CaptureFrame(
    PortableHelperCapturedFrame* frame, std::string* error) {
  struct Call { std::atomic<uint64_t>& count; bool admitted = false;
    ~Call() { if (admitted) --count; } } call{state_->active_calls};
  std::shared_ptr<PortableHelperElevatedManagerSession> session;
  {
    std::lock_guard lock(state_->mutex);
    if (state_->phase != State::Phase::Ready || !state_->session) {
      if (error != nullptr) *error = "per-connection helper is not ready";
      return false;
    }
    session = state_->session;
    ++state_->active_calls; call.admitted = true;
  }
  std::lock_guard session_lock(state_->session_mutex);
  {
    std::lock_guard lock(state_->mutex);
    if (state_->phase != State::Phase::Ready || state_->session != session ||
        state_->cancellation_requested || !session->ready()) {
      if (error != nullptr) *error = "per-connection helper is not ready";
      return false;
    }
  }
  uint64_t request_id = 0;
  if (!next_manager_request_id(state_->next_request_id, &request_id, error))
    return false;
  const bool captured = session->CaptureFrame(request_id, 5000, frame, error);
  if (!captured && !session->ready()) {
    std::lock_guard lock(state_->mutex);
    if (state_->phase == State::Phase::Ready && state_->session == session) {
      state_->phase = State::Phase::Failed;
      state_->reason = error == nullptr || error->empty()
          ? "elevated helper manager stopped during capture"
          : *error;
    }
  }
  return captured;
}

bool PortableHelperElevatedManagerTask::SendInputEvent(
    const chast::InputEvent& event, std::string* error) {
  struct Call { std::atomic<uint64_t>& count; bool admitted = false;
    ~Call() { if (admitted) --count; } } call{state_->active_calls};
  std::shared_ptr<PortableHelperElevatedManagerSession> session;
  {
    std::lock_guard lock(state_->mutex);
    if (state_->phase != State::Phase::Ready || !state_->session) {
      if (error != nullptr) *error = "per-connection helper is not ready";
      return false;
    }
    session = state_->session;
    ++state_->active_calls; call.admitted = true;
  }
  std::lock_guard session_lock(state_->session_mutex);
  {
    std::lock_guard lock(state_->mutex);
    if (state_->phase != State::Phase::Ready || state_->session != session ||
        state_->cancellation_requested || !session->ready()) {
      if (error != nullptr) *error = "per-connection helper is not ready";
      return false;
    }
  }
  uint64_t request_id = 0;
  if (!next_manager_request_id(state_->next_request_id, &request_id, error))
    return false;
  const bool sent = session->SendInputEvent(request_id, event, 5000, error);
  if (!sent && !session->ready()) {
    std::lock_guard lock(state_->mutex);
    if (state_->phase == State::Phase::Ready && state_->session == session) {
      state_->phase = State::Phase::Failed;
      state_->reason = error == nullptr || error->empty()
          ? "elevated helper manager stopped during input forwarding"
          : *error;
    }
  }
  return sent;
}

void PortableHelperElevatedManagerTask::stop_session(
    const std::shared_ptr<State>& state) noexcept {
  std::shared_ptr<PortableHelperElevatedManagerSession> session;
  {
    std::lock_guard lock(state->mutex);
    session = state->session;
  }
  if (!session) return;

  std::string stop_error;
  uint64_t request_id = 0;
  bool stopped = false;
  {
    std::lock_guard session_lock(state->session_mutex);
    stopped = next_manager_request_id(state->next_request_id,
                                      &request_id, &stop_error) &&
        session->Stop(request_id, 10000, &stop_error);
  }
  if (stopped) {
    std::lock_guard lock(state->mutex);
    if (state->session == session) state->session.reset();
    state->cleanup_scheduled = false;
    state->cleanup_reason.clear();
    return;
  }

  {
    std::lock_guard lock(state->mutex);
    state->cleanup_scheduled = false;
  }
  report_cleanup_pending(state, stop_error);
}

void PortableHelperElevatedManagerTask::report_cleanup_pending(
    const std::shared_ptr<State>& state, const std::string& error) noexcept {
  try {
    const std::string detail = error.empty()
        ? "manager cleanup was not confirmed" : error;
    LifecycleNotice observer;
    {
      std::lock_guard lock(state->mutex);
      state->cleanup_reason = "helper cleanup pending: " + detail;
      observer = state->lifecycle_notice;
    }
    if (observer) observer(detail);
  } catch (...) {
    // Cleanup reporting must never interfere with the security cleanup path.
  }
}

}  // namespace chast::host
