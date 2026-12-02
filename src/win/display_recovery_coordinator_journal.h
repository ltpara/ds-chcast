#pragma once

#include "win/display_recovery_coordinator.h"

namespace chast {

constexpr size_t kDisplayRecoveryCoordinatorMaxJournalBytes = 8 * 1024 * 1024;
constexpr size_t kDisplayRecoveryCoordinatorMaxRecordPayloadBytes = 8 * 1024;

enum class DisplayRecoveryCoordinatorRecordKind : uint32_t {
    ActionIntent = 1,
    WorkerReceipt = 2,
    EffectConfirmed = 3,
    // Used only for Verify* actions; this is read-only observation evidence,
    // not proof of a separately supervised worker process.
    ObservationReceipt = 4,
    // A crashed or interrupted write attempt may be adopted only after a fresh
    // independent observation proves that the approved target is already live.
    RecoveryReceipt = 5,
};

struct DisplayRecoveryCoordinatorRecord {
    uint64_t sequence = 0;
    DisplayRecoveryCoordinatorRecordKind kind = DisplayRecoveryCoordinatorRecordKind::ActionIntent;
    uint32_t action_id = 0;
    std::array<uint8_t, 32> action_target_sha256{};
    std::vector<uint8_t> payload;
    std::array<uint8_t, 32> previous_record_sha256{};
    std::array<uint8_t, 32> record_sha256{};
};

// CCOJ1 is a canonical, prefix-appendable record-chain codec bound to the
// exact canonical CCO1 plan bytes. Its hashes detect accidental corruption only.
// WorkerReceipt records supervised work; Verify* actions use ObservationReceipt.
// RecoveryReceipt records a read-only adoption after a prior write worker is
// gone and the exact approved target is independently observed.
// This codec neither authenticates approval claims nor persists data, grants
// action capability, supervises workers, or verifies device effects.
struct DisplayRecoveryCoordinatorJournal {
    std::vector<uint8_t> canonical_plan_bytes;
    std::array<uint8_t, 32> plan_sha256{};
    std::vector<DisplayRecoveryCoordinatorRecord> records;
};

bool create_display_recovery_coordinator_journal(const std::vector<uint8_t>& canonical_plan_bytes,
    DisplayRecoveryCoordinatorJournal& journal, std::string* error);
bool append_display_recovery_coordinator_record(DisplayRecoveryCoordinatorJournal& journal,
    DisplayRecoveryCoordinatorRecordKind kind, uint32_t action_id,
    const std::vector<uint8_t>& payload, std::string* error);
bool validate_display_recovery_coordinator_journal(const DisplayRecoveryCoordinatorJournal& journal,
    std::string* error);
bool encode_display_recovery_coordinator_journal(const DisplayRecoveryCoordinatorJournal& journal,
    std::vector<uint8_t>& bytes, std::string* error);
bool decode_display_recovery_coordinator_journal(const std::vector<uint8_t>& bytes,
    DisplayRecoveryCoordinatorJournal& journal, std::string* error);

} // namespace chast
