#pragma once

#include "chast/control_cleanup_journal.h"

namespace chast {
// Actual read-only process observation, tied to one exact original context.
// A missing process is proved by native STATUS_INVALID_CID, not by treating
// access denial, a timeout or an arbitrary Win32 error as termination.
class ControlCleanupProducerExit {
public:
    enum class Outcome { Exited = 1, PidReused, Absent };
    static std::shared_ptr<const ControlCleanupProducerExit> observe(
        const ControlCleanupContext& original, std::string* error);
    ControlCleanupProducerExit(const ControlCleanupProducerExit&) = delete;
    ControlCleanupProducerExit& operator=(const ControlCleanupProducerExit&) = delete;
    bool matches(const ControlCleanupContext& original) const;
    const ControlCleanupContext& original() const;
    const ControlCleanupContext& observer() const;
    Outcome outcome() const;
    const std::vector<uint8_t>& evidence() const;
private:
    struct Impl;
    explicit ControlCleanupProducerExit(std::shared_ptr<const Impl>);
    std::shared_ptr<const Impl> impl_;
};
} // namespace chast
