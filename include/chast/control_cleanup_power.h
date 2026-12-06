#pragma once
#include "chast/control_cleanup_journal.h"
#include "chast/power_request.h"
#include <memory>

namespace chast {
bool encode_control_cleanup_power_intent(const PowerRequestIntent&, std::vector<uint8_t>&, std::string*);
bool encode_control_cleanup_power_result(const PowerRequestResult&, std::vector<uint8_t>&, std::string*);

// One resource per actual power-request object. The scope's aggregate proof
// cannot resolve this object's API outcomes or substitute another backend.
class ControlCleanupPowerJournal : public std::enable_shared_from_this<ControlCleanupPowerJournal> {
public:
    static std::shared_ptr<ControlCleanupPowerJournal> allocate(std::shared_ptr<ControlCleanupJournal>,
        const ControlCleanupContext&, uint64_t resource, bool keep_display_on, std::string* error);
    ~ControlCleanupPowerJournal();
    bool publish_preparation(std::string*);
    PowerRequestObserver observer();
    bool bind_original();
    bool begin_retirement(std::string*);
    bool complete_retirement(const PowerCleanupStatus&, std::string*);
    bool retire_unused(std::string*); // only when the factory never bound an owner
    bool verified() const;
    const std::string& object_id() const;
    uint64_t resource_id() const;
private:
    struct Impl;
    explicit ControlCleanupPowerJournal(std::unique_ptr<Impl>);
    bool prepare(const PowerRequestIntent&);
    bool not_submitted(const PowerRequestIntent&);
    bool complete(const PowerRequestResult&);
    bool recover_cleanup(uint64_t);
    std::unique_ptr<Impl> impl_;
};
}
