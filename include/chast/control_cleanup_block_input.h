#pragma once
#include "chast/block_input.h"
#include "chast/control_cleanup_journal.h"
namespace chast {
bool encode_control_cleanup_block_input_intent(const BlockInputIntent&, std::vector<uint8_t>&, std::string*);
bool encode_control_cleanup_block_input_result(const BlockInputResult&, std::vector<uint8_t>&, std::string*);
class ControlCleanupBlockInputJournal : public std::enable_shared_from_this<ControlCleanupBlockInputJournal> {
public:
    static std::shared_ptr<ControlCleanupBlockInputJournal> allocate(std::shared_ptr<ControlCleanupJournal>,
        const ControlCleanupContext&, uint64_t resource, std::string*);
    ~ControlCleanupBlockInputJournal();
    BlockInputObserver observer();
    bool bind_original();
    bool begin_retirement(std::string*);
    bool complete_retirement(const BlockInputCleanupStatus&, std::string*);
    bool retire_unused(std::string*);
    bool verified() const;
    const std::string& object_id() const;
private:
    struct Impl;
    explicit ControlCleanupBlockInputJournal(std::unique_ptr<Impl>);
    bool prepare_owner(const BlockInputThreadContext&);
    bool prepare(const BlockInputIntent&);
    bool not_submitted(const BlockInputIntent&);
    bool complete(const BlockInputResult&);
    bool recover_cleanup(uint64_t);
    std::unique_ptr<Impl> impl_;
};
}
