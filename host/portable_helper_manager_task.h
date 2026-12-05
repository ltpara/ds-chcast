#pragma once

#include "chast/elevation.h"
#include "portable_helper_manager_channel.h"

#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace chast::host {

// Owns the asynchronous elevated-manager startup for one viewer approval.
// Cancellation is non-blocking while runas/UAC is pending; the background
// transaction revalidates before grant delivery and stops a manager that wins
// a race with cancellation.
class PortableHelperElevatedManagerTask final : public chast::IElevationTask {
 public:
  using LifecycleNotice = std::function<void(const std::string&)>;

  static std::shared_ptr<PortableHelperElevatedManagerTask> Start(
      PortableHelperLocalApprovalReceipt&& approval, uint32_t timeout_ms,
      PortableHelperElevatedManagerSession::Revalidate revalidate,
      std::string* error, PortableHelperElevatedManagerSession::Launcher launcher = {},
      LifecycleNotice lifecycle_notice = {});
  ~PortableHelperElevatedManagerTask() override;

  PortableHelperElevatedManagerTask(const PortableHelperElevatedManagerTask&) =
      delete;
  PortableHelperElevatedManagerTask& operator=(
      const PortableHelperElevatedManagerTask&) = delete;

  chast::ElevationState poll() override;
  void commit() override;
  // Immediately closes the task's Ready gate; if a capture RPC is in flight,
  // bounded Stop/exit cleanup continues on a background thread so the viewer
  // control loop is not held behind the RPC.
  void cancel() override;
  chast::ElevationCleanupStatus cleanup_status() const override;

  bool ready() const;
  bool CaptureFrame(PortableHelperCapturedFrame* frame, std::string* error);
  bool SendInputEvent(const chast::InputEvent& event, std::string* error);

 private:
  struct State;
  explicit PortableHelperElevatedManagerTask(std::shared_ptr<State> state);
  static void stop_session(const std::shared_ptr<State>& state) noexcept;
  static void report_cleanup_pending(const std::shared_ptr<State>& state,
                                    const std::string& error) noexcept;

  std::shared_ptr<State> state_;
};

}  // namespace chast::host
