#pragma once
#include "chast/control_cleanup_journal.h"
#include "chast/file_source_observer.h"

namespace chast {
bool encode_file_source_binding(const FileSourceBinding&, std::vector<uint8_t>&, std::string*);
bool encode_file_source_intent(const FileSourceIntent&, std::vector<uint8_t>&, std::string*);
bool encode_file_source_result(const FileSourceResult&, std::vector<uint8_t>&, std::string*);
class ControlCleanupSourceJournal : public std::enable_shared_from_this<ControlCleanupSourceJournal> {
public:
    static std::shared_ptr<ControlCleanupSourceJournal> allocate(std::shared_ptr<ControlCleanupJournal>,
        const ControlCleanupContext&, FileSourceBinding, std::string*);
    ~ControlCleanupSourceJournal();
    bool prepare_binding(std::string*);
    FileSourceObserver observer();
    bool retain_original(FileSourceCallObservation);
    void close_admission();
    bool begin_retirement(std::string*);
    bool retry(std::string*);
    bool verified() const;
    bool creation_authorized() const;
    bool native_authorized(uint64_t sequence, uint64_t handle, uint8_t api, uint64_t offset, uint32_t requested) const;
    bool belongs_to(const std::shared_ptr<ControlCleanupJournal>&, const ControlCleanupContext&, uint64_t file, const std::string&) const;
    const FileSourceBinding& binding() const;
    std::vector<uint8_t> evidence() const;
private:
    struct Impl;
    explicit ControlCleanupSourceJournal(std::unique_ptr<Impl>);
    bool prepare(const FileSourceIntent&);
    bool not_submitted(const FileSourceIntent&);
    bool complete(const FileSourceResult&);
    bool recover_cleanup();
    std::unique_ptr<Impl> impl_;
};
} // namespace chast
