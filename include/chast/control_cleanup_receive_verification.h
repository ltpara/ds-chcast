#pragma once
#include "chast/control_cleanup_receive_recovery.h"

namespace chast {
// Retains its own reopened read-only file owners and hash state until their
// actual cleanup is durably confirmed. The original obligations remain open.
// The resulting proof authorizes no write, truncation, rename or resume.
class ControlCleanupReceiveVerification : public std::enable_shared_from_this<ControlCleanupReceiveVerification> {
    friend class HostSecurity;
    friend class ControlCleanupJournal;
    friend class ControlCleanupReceiveResumeClaim;
    bool resume_ready(const ControlCleanupJournal&, const std::string& fence) const;
    ControlCleanupReceiveRecoveryRequest resume_request(const ControlCleanupContext&) const;
    std::string recovery_session() const;
    ControlCleanupContext recovery_context() const;
    std::vector<uint8_t> terminal_evidence() const;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    explicit ControlCleanupReceiveVerification(std::unique_ptr<Impl>);
public:
    static std::shared_ptr<ControlCleanupReceiveVerification> allocate(
        const std::shared_ptr<ControlCleanupReceiveRecoveryClaim>&, const std::shared_ptr<HostSecurity>&,
        std::function<int64_t()> clock, std::string*);
    ~ControlCleanupReceiveVerification();
    ControlCleanupReceiveVerification(const ControlCleanupReceiveVerification&) = delete;
    ControlCleanupReceiveVerification& operator=(const ControlCleanupReceiveVerification&) = delete;
    bool run(std::string*);
    bool cleanup(std::string*);
    bool verified() const;
    bool cleaned() const;
    uint64_t observed_length() const;
    const std::vector<uint8_t>& evidence() const;
};
}
