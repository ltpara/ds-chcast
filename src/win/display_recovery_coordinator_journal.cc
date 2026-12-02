#define NOMINMAX
#include "win/display_recovery_coordinator_journal.h"
#include <bcrypt.h>
#include <algorithm>
#include <cstring>

namespace chast {
namespace {
constexpr uint32_t kMagic = 0x314a4343; // CCJ1
constexpr uint32_t kVersion = 1;
constexpr size_t kDigestBytes = 32;
constexpr uint64_t kMaxRecords = kDisplayRecoveryCoordinatorMaxActions * 3ull;

bool fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}

DisplayRecoveryCoordinatorRecordKind receipt_kind(
    DisplayRecoveryCoordinatorActionKind action) {
    switch (action) {
    case DisplayRecoveryCoordinatorActionKind::VerifyLayout:
    case DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode:
    case DisplayRecoveryCoordinatorActionKind::VerifySavedMode:
        return DisplayRecoveryCoordinatorRecordKind::ObservationReceipt;
    default:
        return DisplayRecoveryCoordinatorRecordKind::WorkerReceipt;
    }
}

bool is_readonly_action(DisplayRecoveryCoordinatorActionKind action) {
    return action == DisplayRecoveryCoordinatorActionKind::VerifyLayout ||
        action == DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode ||
        action == DisplayRecoveryCoordinatorActionKind::VerifySavedMode;
}

bool valid_stage_kind(DisplayRecoveryCoordinatorActionKind action, uint32_t stage,
    DisplayRecoveryCoordinatorRecordKind kind) {
    if (stage == 0) return kind == DisplayRecoveryCoordinatorRecordKind::ActionIntent;
    if (stage == 1) {
        return kind == receipt_kind(action) ||
            (!is_readonly_action(action) && kind == DisplayRecoveryCoordinatorRecordKind::RecoveryReceipt);
    }
    return stage == 2 && kind == DisplayRecoveryCoordinatorRecordKind::EffectConfirmed;
}

bool sha256(const uint8_t* data, size_t size, std::array<uint8_t, kDigestBytes>& digest) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD object_size = 0, returned = 0;
    std::vector<uint8_t> object;
    bool ok = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
        BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&object_size),
            sizeof(object_size), &returned, 0) >= 0 && returned == sizeof(object_size) && object_size;
    if (ok) {
        object.resize(object_size);
        ok = BCryptCreateHash(algorithm, &hash, object.data(), object_size, nullptr, 0, 0) >= 0 &&
            (size == 0 || (data && size <= ULONG_MAX &&
                BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0) >= 0)) &&
            BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) >= 0;
    }
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    return ok;
}

struct Writer {
    std::vector<uint8_t> bytes;
    bool good = true;
    bool reserve(size_t count) {
        if (!good || bytes.size() > kDisplayRecoveryCoordinatorMaxJournalBytes ||
            count > kDisplayRecoveryCoordinatorMaxJournalBytes - bytes.size()) {
            good = false;
            return false;
        }
        return true;
    }
    void u32(uint32_t value) {
        if (!reserve(4)) return;
        for (unsigned i = 0; i != 4; ++i) bytes.push_back(static_cast<uint8_t>(value >> (i * 8)));
    }
    void u64(uint64_t value) {
        if (!reserve(8)) return;
        for (unsigned i = 0; i != 8; ++i) bytes.push_back(static_cast<uint8_t>(value >> (i * 8)));
    }
    void raw(const uint8_t* data, size_t size) {
        if ((size && !data) || !reserve(size)) { good = false; return; }
        if (size) bytes.insert(bytes.end(), data, data + size);
    }
    void blob(const std::vector<uint8_t>& value) {
        if (value.size() > UINT32_MAX || value.size() > kDisplayRecoveryCoordinatorMaxJournalBytes - 4 ||
            bytes.size() > kDisplayRecoveryCoordinatorMaxJournalBytes - 4 - value.size()) {
            good = false;
            return;
        }
        u32(static_cast<uint32_t>(value.size()));
        raw(value.data(), value.size());
    }
};

struct Reader {
    const std::vector<uint8_t>& bytes;
    size_t at = 0;
    bool good = true;
    bool take(size_t count, const uint8_t*& value) {
        if (!good || at > bytes.size() || count > bytes.size() - at) {
            good = false;
            return false;
        }
        value = bytes.data() + at;
        at += count;
        return true;
    }
    uint32_t u32() {
        const uint8_t* value = nullptr;
        if (!take(4, value)) return 0;
        return uint32_t(value[0]) | (uint32_t(value[1]) << 8) |
            (uint32_t(value[2]) << 16) | (uint32_t(value[3]) << 24);
    }
    uint64_t u64() {
        const uint8_t* value = nullptr;
        if (!take(8, value)) return 0;
        uint64_t result = 0;
        for (unsigned i = 0; i != 8; ++i) result |= uint64_t(value[i]) << (i * 8);
        return result;
    }
    bool raw(uint8_t* destination, size_t count) {
        const uint8_t* value = nullptr;
        if (!take(count, value)) return false;
        if (count) std::copy(value, value + count, destination);
        return true;
    }
    bool blob(std::vector<uint8_t>& value, size_t limit) {
        const uint32_t count = u32();
        if (!good || count > limit) { good = false; return false; }
        const uint8_t* data = nullptr;
        if (!take(count, data)) return false;
        value.assign(data, data + count);
        return true;
    }
};

bool record_hash(const DisplayRecoveryCoordinatorRecord& record,
    std::array<uint8_t, kDigestBytes>& digest) {
    Writer writer;
    writer.u64(record.sequence);
    writer.u32(static_cast<uint32_t>(record.kind));
    writer.u32(record.action_id);
    writer.raw(record.action_target_sha256.data(), record.action_target_sha256.size());
    writer.blob(record.payload);
    writer.raw(record.previous_record_sha256.data(), record.previous_record_sha256.size());
    return writer.good && sha256(writer.bytes.data(), writer.bytes.size(), digest);
}

bool encode_record_frame(const DisplayRecoveryCoordinatorRecord& record,
    std::vector<uint8_t>& frame, std::string* error) {
    Writer payload;
    payload.u64(record.sequence);
    payload.u32(static_cast<uint32_t>(record.kind));
    payload.u32(record.action_id);
    payload.raw(record.action_target_sha256.data(), record.action_target_sha256.size());
    payload.blob(record.payload);
    payload.raw(record.previous_record_sha256.data(), record.previous_record_sha256.size());
    payload.raw(record.record_sha256.data(), record.record_sha256.size());
    constexpr size_t fixed_bytes = 8 + 4 + 4 + 32 + 4 + 32 + 32;
    if (!payload.good || payload.bytes.size() < fixed_bytes ||
        payload.bytes.size() > fixed_bytes + kDisplayRecoveryCoordinatorMaxRecordPayloadBytes)
        return fail(error, "CCOJ1 record frame exceeds its bounds");
    Writer framed;
    framed.u32(static_cast<uint32_t>(payload.bytes.size()));
    framed.raw(payload.bytes.data(), payload.bytes.size());
    if (!framed.good) return fail(error, "CCOJ1 record frame cannot be encoded");
    frame = std::move(framed.bytes);
    return true;
}

bool serialize_body(const DisplayRecoveryCoordinatorJournal& journal, std::vector<uint8_t>& body,
    std::string* error) {
    if (journal.canonical_plan_bytes.empty() ||
        journal.canonical_plan_bytes.size() > kDisplayRecoveryCoordinatorMaxDecisionBytes ||
        journal.records.size() > kMaxRecords)
        return fail(error, "CCOJ1 plan or record count is outside its bounds");
    Writer writer;
    writer.u32(kMagic);
    writer.u32(kVersion);
    writer.blob(journal.canonical_plan_bytes);
    writer.raw(journal.plan_sha256.data(), journal.plan_sha256.size());
    std::array<uint8_t, kDigestBytes> header_digest{};
    if (!writer.good || !sha256(writer.bytes.data(), writer.bytes.size(), header_digest))
        return fail(error, "cannot checksum the CCOJ1 immutable plan header");
    writer.raw(header_digest.data(), header_digest.size());
    for (const auto& record : journal.records) {
        std::vector<uint8_t> frame;
        if (!encode_record_frame(record, frame, error)) return false;
        writer.raw(frame.data(), frame.size());
    }
    if (!writer.good) return fail(error, "CCOJ1 journal exceeds its bounded encoding");
    body = std::move(writer.bytes);
    return true;
}

bool validate_records(const DisplayRecoveryCoordinatorPlan& plan,
    const DisplayRecoveryCoordinatorJournal& journal, std::string* error) {
    if (journal.records.size() > plan.actions.size() * 3ull)
        return fail(error, "CCOJ1 contains more action records than the selected plan permits");
    uint64_t expected_sequence = 1;
    size_t action_index = 0;
    uint32_t stage = 0; // Intent, supervised receipt, independent effect confirmation.
    auto previous = journal.plan_sha256;
    for (const auto& record : journal.records) {
        if (action_index >= plan.actions.size() || record.sequence != expected_sequence ||
            record.action_id != plan.actions[action_index].id ||
            record.action_target_sha256 != plan.actions[action_index].target_sha256 ||
            record.previous_record_sha256 != previous || record.payload.size() > kDisplayRecoveryCoordinatorMaxRecordPayloadBytes)
            return fail(error, "CCOJ1 record sequence, action binding, hash chain, or payload size is invalid");
        if (!valid_stage_kind(plan.actions[action_index].kind, stage, record.kind) || record.payload.empty())
            return fail(error, "CCOJ1 action must advance Intent, its action-kind-specific receipt, then effect confirmation");
        std::array<uint8_t, kDigestBytes> digest{};
        if (!record_hash(record, digest) || digest != record.record_sha256)
            return fail(error, "CCOJ1 record digest is invalid");
        previous = digest;
        ++expected_sequence;
        if (++stage == 3) {
            stage = 0;
            ++action_index;
        }
    }
    return true;
}
} // namespace

bool create_display_recovery_coordinator_journal(const std::vector<uint8_t>& canonical_plan_bytes,
    DisplayRecoveryCoordinatorJournal& journal, std::string* error) {
    journal = {};
    if (error) error->clear();
    if (canonical_plan_bytes.empty() || canonical_plan_bytes.size() > kDisplayRecoveryCoordinatorMaxDecisionBytes)
        return fail(error, "CCOJ1 requires a bounded canonical CCO1 plan");
    DisplayRecoveryCoordinatorPlan plan;
    if (!decode_display_recovery_coordinator_plan(canonical_plan_bytes, plan, error)) return false;
    DisplayRecoveryCoordinatorJournal candidate;
    candidate.canonical_plan_bytes = canonical_plan_bytes;
    if (!sha256(candidate.canonical_plan_bytes.data(), candidate.canonical_plan_bytes.size(), candidate.plan_sha256))
        return fail(error, "cannot bind CCOJ1 to the exact CCO1 plan bytes");
    journal = std::move(candidate);
    return true;
}

bool append_display_recovery_coordinator_record(DisplayRecoveryCoordinatorJournal& journal,
    DisplayRecoveryCoordinatorRecordKind kind, uint32_t action_id,
    const std::vector<uint8_t>& payload, std::string* error) {
    if (error) error->clear();
    if (!validate_display_recovery_coordinator_journal(journal, error)) return false;
    if (payload.size() > kDisplayRecoveryCoordinatorMaxRecordPayloadBytes)
        return fail(error, "CCOJ1 record payload exceeds its limit");
    DisplayRecoveryCoordinatorPlan plan;
    if (!decode_display_recovery_coordinator_plan(journal.canonical_plan_bytes, plan, error)) return false;
    if (journal.records.size() >= plan.actions.size() * 3ull)
        return fail(error, "CCOJ1 selected action DAG is already complete");
    const size_t action_index = journal.records.size() / 3;
    const uint32_t stage = static_cast<uint32_t>(journal.records.size() % 3);
    if (!valid_stage_kind(plan.actions[action_index].kind, stage, kind) ||
        action_id != plan.actions[action_index].id || payload.empty())
        return fail(error, "CCOJ1 append would skip or reorder an action state transition");
    DisplayRecoveryCoordinatorRecord record;
    record.sequence = journal.records.size() + 1;
    record.kind = kind;
    record.action_id = action_id;
    record.action_target_sha256 = plan.actions[action_index].target_sha256;
    record.payload = payload;
    record.previous_record_sha256 = journal.records.empty() ? journal.plan_sha256 : journal.records.back().record_sha256;
    if (!record_hash(record, record.record_sha256))
        return fail(error, "cannot hash the CCOJ1 action record");
    auto candidate = journal;
    candidate.records.push_back(std::move(record));
    if (!validate_display_recovery_coordinator_journal(candidate, error)) return false;
    std::vector<uint8_t> body;
    if (!serialize_body(candidate, body, error)) return false;
    journal = std::move(candidate);
    return true;
}

bool validate_display_recovery_coordinator_journal(const DisplayRecoveryCoordinatorJournal& journal,
    std::string* error) {
    if (error) error->clear();
    if (journal.canonical_plan_bytes.empty() ||
        journal.canonical_plan_bytes.size() > kDisplayRecoveryCoordinatorMaxDecisionBytes)
        return fail(error, "CCOJ1 plan bytes are outside their bounds");
    std::array<uint8_t, kDigestBytes> plan_digest{};
    if (!sha256(journal.canonical_plan_bytes.data(), journal.canonical_plan_bytes.size(), plan_digest) ||
        plan_digest != journal.plan_sha256)
        return fail(error, "CCOJ1 exact plan-byte binding is invalid");
    DisplayRecoveryCoordinatorPlan plan;
    if (!decode_display_recovery_coordinator_plan(journal.canonical_plan_bytes, plan, error) ||
        !validate_records(plan, journal, error)) return false;
    std::vector<uint8_t> body;
    return serialize_body(journal, body, error);
}

bool encode_display_recovery_coordinator_journal(const DisplayRecoveryCoordinatorJournal& journal,
    std::vector<uint8_t>& bytes, std::string* error) {
    bytes.clear();
    if (!validate_display_recovery_coordinator_journal(journal, error)) return false;
    std::vector<uint8_t> body;
    if (!serialize_body(journal, body, error)) return false;
    bytes = std::move(body);
    return true;
}

bool decode_display_recovery_coordinator_journal(const std::vector<uint8_t>& bytes,
    DisplayRecoveryCoordinatorJournal& journal, std::string* error) {
    journal = {};
    if (error) error->clear();
    if (bytes.size() < 8 + 4 + kDigestBytes + kDigestBytes ||
        bytes.size() > kDisplayRecoveryCoordinatorMaxJournalBytes)
        return fail(error, "CCOJ1 journal length is outside its bounds");
    Reader reader{bytes};
    if (reader.u32() != kMagic || reader.u32() != kVersion)
        return fail(error, "CCOJ1 journal header is unsupported");
    DisplayRecoveryCoordinatorJournal candidate;
    if (!reader.blob(candidate.canonical_plan_bytes, kDisplayRecoveryCoordinatorMaxDecisionBytes) ||
        !reader.raw(candidate.plan_sha256.data(), candidate.plan_sha256.size()))
        return fail(error, "CCOJ1 plan binding is truncated or oversized");
    const size_t header_size = reader.at;
    std::array<uint8_t, kDigestBytes> header_digest{};
    if (!reader.raw(header_digest.data(), header_digest.size()))
        return fail(error, "CCOJ1 immutable plan header checksum is truncated");
    std::array<uint8_t, kDigestBytes> expected_header_digest{};
    if (!sha256(bytes.data(), header_size, expected_header_digest) || header_digest != expected_header_digest)
        return fail(error, "CCOJ1 immutable plan header checksum is invalid");
    DisplayRecoveryCoordinatorPlan plan;
    if (!decode_display_recovery_coordinator_plan(candidate.canonical_plan_bytes, plan, error))
        return fail(error, "CCOJ1 does not contain a valid canonical CCO1 plan");
    while (reader.at < bytes.size()) {
        const uint32_t frame_size = reader.u32();
        constexpr uint32_t fixed_bytes = 8 + 4 + 4 + 32 + 4 + 32 + 32;
        if (!reader.good || frame_size < fixed_bytes ||
            frame_size > fixed_bytes + kDisplayRecoveryCoordinatorMaxRecordPayloadBytes)
            return fail(error, "CCOJ1 record frame length is invalid or truncated");
        const uint8_t* frame_data = nullptr;
        if (!reader.take(frame_size, frame_data))
            return fail(error, "CCOJ1 record frame is truncated");
        std::vector<uint8_t> frame_bytes(frame_data, frame_data + frame_size);
        Reader frame{frame_bytes};
        DisplayRecoveryCoordinatorRecord record;
        record.sequence = frame.u64();
        record.kind = static_cast<DisplayRecoveryCoordinatorRecordKind>(frame.u32());
        record.action_id = frame.u32();
        if (!frame.raw(record.action_target_sha256.data(), record.action_target_sha256.size()) ||
            !frame.blob(record.payload, kDisplayRecoveryCoordinatorMaxRecordPayloadBytes) ||
            !frame.raw(record.previous_record_sha256.data(), record.previous_record_sha256.size()) ||
            !frame.raw(record.record_sha256.data(), record.record_sha256.size()) ||
            !frame.good || frame.at != frame_bytes.size())
            return fail(error, "CCOJ1 action record is truncated or oversized");
        candidate.records.push_back(std::move(record));
        if (candidate.records.size() > std::min<uint64_t>(kMaxRecords, plan.actions.size() * 3ull))
            return fail(error, "CCOJ1 action record count is invalid");
    }
    if (!reader.good || reader.at != bytes.size() ||
        !validate_display_recovery_coordinator_journal(candidate, error))
        return fail(error, "CCOJ1 journal contains trailing, truncated, or invalid records");
    journal = std::move(candidate);
    return true;
}

} // namespace chast
