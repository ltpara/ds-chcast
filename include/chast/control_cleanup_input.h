#pragma once

#include "chast/control_cleanup_journal.h"
#include "chast/input.h"
#include <memory>

namespace chast {

// Canonical fields, never raw Win32 struct bytes/padding. Handle-valued
// pointer metadata is recorded as an inert integer, not a recovery handle.
bool encode_control_cleanup_input_intent(const InputSideEffectIntent&,
    std::vector<uint8_t>& payload, std::string* error);
bool encode_control_cleanup_input_result(const InputSideEffectResult&,
    std::vector<uint8_t>& payload, std::string* error);

// One owner per InputInjector instance, including its original-thread release
// and abandoned-desktop retry. A replacement injector needs a new resource id.
// The original session must already be durably admitted before creation.
class ControlCleanupInputJournal : public std::enable_shared_from_this<ControlCleanupInputJournal> {
public:
    static std::shared_ptr<ControlCleanupInputJournal> create(
        std::shared_ptr<ControlCleanupJournal>, const ControlCleanupContext&,
        uint64_t resource, std::string* error, size_t initial_cleanup_records = 64);
    ~ControlCleanupInputJournal();
    InputSideEffectObserver observer();
    bool begin_retirement(std::string* error);
    bool complete_retirement(const InputCleanupStatus&, std::string* error);
    std::string error() const;
private:
    struct Impl;
    explicit ControlCleanupInputJournal(std::unique_ptr<Impl>);
    bool prepare(const InputSideEffectIntent&);
    bool complete(const InputSideEffectResult&);
    bool recover_cleanup(uint64_t sequence);
    std::unique_ptr<Impl> impl_;
};
} // namespace chast
