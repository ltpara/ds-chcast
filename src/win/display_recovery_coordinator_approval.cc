#define NOMINMAX
#include "win/display_recovery_coordinator_approval.h"
#include "win/display_driver_pending.h"
#include "win/machine_state_file_store.h"
#include "chast/machine_state_security.h"
#include "chast/security.h"
#include "chast/virtual_display.h"
#include "win/display_uninstall_topology.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
#include <sddl.h>
#include <vector>

namespace chast {
namespace {
constexpr char kApprovalMagic[] = "CCOA1";
constexpr uint32_t kApprovalVersion = 1;
constexpr size_t kMaxApprovalBytes = 2048;

bool fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}

bool approval_hex_id(const std::string& value) {
    return value.size() == 32 && std::all_of(value.begin(), value.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

bool valid_sid(const std::string& value) {
    if (value.empty() || value.size() >= 256 || value.find('\0') != std::string::npos) return false;
    PSID sid = nullptr;
    if (!ConvertStringSidToSidA(value.c_str(), &sid)) return false;
    LPSTR canonical = nullptr;
    const bool valid = IsValidSid(sid) && ConvertSidToStringSidA(sid, &canonical) && value == canonical;
    if (canonical) LocalFree(canonical);
    LocalFree(sid);
    return valid;
}

bool valid_utc(const std::string& value) {
    if (value.size() != 20 || value[4] != '-' || value[7] != '-' || value[10] != 'T' ||
        value[13] != ':' || value[16] != ':' || value[19] != 'Z') return false;
    for (size_t i = 0; i < value.size(); ++i) {
        if (i == 4 || i == 7 || i == 10 || i == 13 || i == 16 || i == 19) continue;
        if (value[i] < '0' || value[i] > '9') return false;
    }
    return true;
}

struct Writer {
    std::vector<uint8_t> bytes;
    bool good = true;

    void raw(const void* data, size_t size) {
        if (!good || (!data && size) || size > kMaxApprovalBytes - std::min(kMaxApprovalBytes, bytes.size())) {
            good = false;
            return;
        }
        const auto* first = static_cast<const uint8_t*>(data);
        bytes.insert(bytes.end(), first, first + size);
    }
    void u32(uint32_t value) {
        uint8_t data[4]{};
        for (unsigned i = 0; i != 4; ++i) data[i] = static_cast<uint8_t>(value >> (i * 8));
        raw(data, sizeof(data));
    }
    void u64(uint64_t value) {
        uint8_t data[8]{};
        for (unsigned i = 0; i != 8; ++i) data[i] = static_cast<uint8_t>(value >> (i * 8));
        raw(data, sizeof(data));
    }
    void text(const std::string& value, size_t limit) {
        if (value.size() > limit || value.size() > UINT32_MAX) { good = false; return; }
        u32(static_cast<uint32_t>(value.size()));
        raw(value.data(), value.size());
    }
};

struct Reader {
    const std::vector<uint8_t>& bytes;
    size_t at = 0;
    bool good = true;

    bool take(size_t size, const uint8_t*& data) {
        if (!good || at > bytes.size() || size > bytes.size() - at) {
            good = false;
            return false;
        }
        data = bytes.data() + at;
        at += size;
        return true;
    }
    uint32_t u32() {
        const uint8_t* data = nullptr;
        if (!take(4, data)) return 0;
        return uint32_t(data[0]) | (uint32_t(data[1]) << 8) |
            (uint32_t(data[2]) << 16) | (uint32_t(data[3]) << 24);
    }
    uint64_t u64() {
        const uint8_t* data = nullptr;
        if (!take(8, data)) return 0;
        uint64_t value = 0;
        for (unsigned i = 0; i != 8; ++i) value |= uint64_t(data[i]) << (i * 8);
        return value;
    }
    bool raw(void* output, size_t size) {
        const uint8_t* data = nullptr;
        if (!take(size, data)) return false;
        if (size) std::copy(data, data + size, static_cast<uint8_t*>(output));
        return true;
    }
    bool text(std::string& value, size_t limit) {
        const uint32_t size = u32();
        if (!good || size > limit) { good = false; return false; }
        const uint8_t* data = nullptr;
        if (!take(size, data)) return false;
        value.assign(reinterpret_cast<const char*>(data), size);
        return value.find('\0') == std::string::npos;
    }
};

bool encode_approval(const DisplayRecoveryCoordinatorApproval& approval,
    std::vector<uint8_t>& bytes, std::string* error) {
    bytes.clear();
    const auto& context = approval.context;
    if (!approval_hex_id(approval.operation_id) || !approval_hex_id(approval.source_decision_id) || !approval_hex_id(approval.decision_id) ||
        !valid_sid(approval.administrator_sid) || approval.administrator_sid != context.owner_sid ||
        !valid_sid(context.owner_sid) || !context.has_boot_id || !context.authentication_id ||
        !valid_utc(approval.approved_at_utc) ||
        std::all_of(approval.canonical_plan_sha256.begin(), approval.canonical_plan_sha256.end(), [](uint8_t b) { return b == 0; }))
        return fail(error, "CCOA1 approval identity or authenticated context is incomplete");

    Writer writer;
    writer.raw(kApprovalMagic, sizeof(kApprovalMagic) - 1);
    writer.u32(kApprovalVersion);
    writer.raw(approval.canonical_plan_sha256.data(), approval.canonical_plan_sha256.size());
    writer.text(approval.operation_id, 32);
    writer.text(approval.source_decision_id, 32);
    writer.text(approval.decision_id, 32);
    writer.text(approval.administrator_sid, 255);
    writer.text(context.owner_sid, 255);
    writer.u32(context.session_id);
    writer.u32(context.boot_id);
    writer.u64(context.authentication_id);
    writer.u64(context.paired_authentication_id);
    writer.text(approval.approved_at_utc, 20);
    std::array<uint8_t, 32> checksum{};
    if (!writer.good || !sha256(writer.bytes.data(), writer.bytes.size(), checksum))
        return fail(error, "cannot encode or checksum the CCOA1 administrator approval");
    writer.raw(checksum.data(), checksum.size());
    if (!writer.good) return fail(error, "CCOA1 administrator approval exceeds its size bound");
    bytes = std::move(writer.bytes);
    return true;
}

bool decode_approval(const std::vector<uint8_t>& bytes, DisplayRecoveryCoordinatorApproval& approval,
    std::string* error) {
    approval = {};
    if (bytes.size() > kMaxApprovalBytes || bytes.size() < 5 + 4 + 32 + 32) return fail(error, "CCOA1 approval size is invalid");
    Reader reader{bytes};
    char magic[sizeof(kApprovalMagic) - 1]{};
    uint32_t version = 0;
    DisplayRecoveryCoordinatorApproval candidate;
    if (!reader.raw(magic, sizeof(magic)) || std::memcmp(magic, kApprovalMagic, sizeof(magic)) ||
        (version = reader.u32()) != kApprovalVersion ||
        !reader.raw(candidate.canonical_plan_sha256.data(), candidate.canonical_plan_sha256.size()) ||
        !reader.text(candidate.operation_id, 32) || !reader.text(candidate.source_decision_id, 32) ||
        !reader.text(candidate.decision_id, 32) || !reader.text(candidate.administrator_sid, 255) ||
        !reader.text(candidate.context.owner_sid, 255))
        return fail(error, "CCOA1 approval is malformed or uses an unsupported version");
    candidate.context.session_id = reader.u32();
    candidate.context.boot_id = reader.u32();
    candidate.context.authentication_id = reader.u64();
    candidate.context.paired_authentication_id = reader.u64();
    candidate.context.has_boot_id = true;
    if (!reader.text(candidate.approved_at_utc, 20)) return fail(error, "CCOA1 approval timestamp is invalid");
    const size_t checksum_offset = reader.at;
    std::array<uint8_t, 32> stored_checksum{};
    if (!reader.raw(stored_checksum.data(), stored_checksum.size()) || reader.at != bytes.size())
        return fail(error, "CCOA1 approval is truncated or contains trailing bytes");
    std::array<uint8_t, 32> computed_checksum{};
    if (!sha256(bytes.data(), checksum_offset, computed_checksum) || computed_checksum != stored_checksum)
        return fail(error, "CCOA1 approval checksum does not match");
    std::vector<uint8_t> canonical;
    if (!encode_approval(candidate, canonical, error) || canonical != bytes)
        return fail(error, "CCOA1 approval is invalid or noncanonical");
    approval = std::move(candidate);
    return true;
}

bool current_administrator_sid(std::string& sid_text, std::string* error) {
    sid_text.clear();
    if (!process_is_elevated_administrator()) return fail(error, "an elevated administrator is required to approve the recovery plan");
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return fail(error, "cannot open the current administrator token");
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    std::vector<BYTE> storage(needed);
    const bool read = needed && GetTokenInformation(token, TokenUser, storage.data(), needed, &needed);
    CloseHandle(token);
    if (!read) return fail(error, "cannot read the current administrator SID");
    const auto* user = reinterpret_cast<const TOKEN_USER*>(storage.data());
    LPSTR text = nullptr;
    if (!IsValidSid(user->User.Sid) || !ConvertSidToStringSidA(user->User.Sid, &text))
        return fail(error, "the current administrator SID is invalid");
    sid_text = text;
    LocalFree(text);
    return valid_sid(sid_text) || fail(error, "the current administrator SID is not canonical");
}

bool current_approval_context(const DisplayRecoveryCoordinatorPlan& plan,
    DisplayUninstallDesktopContext& context, std::string& actor_sid, std::string* error) {
    if (!current_administrator_sid(actor_sid, error) || !read_display_uninstall_context(context, error) ||
        actor_sid != context.owner_sid || !context.has_boot_id || !context.authentication_id)
        return fail(error, "approval requires the elevated administrator's exact current boot and linked-logon identity");
    for (const auto& source : plan.sources) {
        if (source.binding.recovery.identity.context != context)
            return fail(error, "approval context differs from one of the plan's exact bound source transactions");
    }
    return true;
}

bool read_file(HANDLE file, std::vector<uint8_t>& bytes, std::string* error) {
    bytes.clear();
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > static_cast<LONGLONG>(kMaxApprovalBytes))
        return fail(error, "CCOA1 approval file size is invalid");
    bytes.resize(static_cast<size_t>(size.QuadPart));
    LARGE_INTEGER start{};
    if (!SetFilePointerEx(file, start, nullptr, FILE_BEGIN)) return fail(error, "cannot seek to the CCOA1 approval");
    DWORD read = 0;
    if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size())
        return fail(error, "cannot read the complete CCOA1 approval");
    return true;
}

bool write_file(HANDLE file, const std::vector<uint8_t>& bytes, std::string* error) {
    DWORD written = 0;
    return WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size()
        ? true : fail(error, "CCOA1 approval write was incomplete; preserve any published state");
}

bool load_approval_record(const DisplayRecoveryCoordinatorReview& review,
    DisplayRecoveryCoordinatorApproval& approval,
    std::string* error) {
    const auto path = display_driver_recovery_coordinator_approval_path();
    if (path.empty() || !machine_state_directory_trusted(std::filesystem::path(path).parent_path().wstring(), error))
        return false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return fail(error, "the immutable CCOA1 approval is absent or inaccessible");
    std::vector<uint8_t> bytes;
    DisplayRecoveryCoordinatorApproval candidate;
    const bool loaded = machine_state_store_identity_matches(file, path, error) && read_file(file, bytes, error) &&
        decode_approval(bytes, candidate, error);
    CloseHandle(file);
    if (!loaded) return false;
    if (candidate.operation_id != review.plan.operation_id ||
        candidate.source_decision_id != review.plan.source_decision_id ||
        candidate.decision_id != review.plan.decision_id ||
        candidate.canonical_plan_sha256 != review.canonical_plan_sha256)
        return fail(error, "CCOA1 approval belongs to different canonical plan bytes or decision identities");
    DisplayUninstallDesktopContext current;
    std::string actor_sid;
    if (!current_approval_context(review.plan, current, actor_sid, error) || current != candidate.context ||
        actor_sid != candidate.administrator_sid)
        return fail(error, "CCOA1 approval belongs to a different administrator or boot/login context");
    approval = std::move(candidate);
    return true;
}

bool prepare_pending_review_session(
    std::unique_ptr<DisplayDriverRecoveryReservation>& reservation, HANDLE& store,
    std::vector<uint8_t>& bootstrap_plan_bytes, std::string* error) {
    reservation.reset();
    store = INVALID_HANDLE_VALUE;
    bootstrap_plan_bytes.clear();
    DisplayRecoveryCoordinatorPlan bootstrap_plan;
    if (!read_display_recovery_coordinator_plan_bootstrap(bootstrap_plan, bootstrap_plan_bytes, error)) return false;

    DisplayDriverRecoverySelection selection;
    for (const auto& source : bootstrap_plan.sources) {
        const auto& identity = source.binding.recovery.identity;
        if (identity.transaction_id.size() != 32) {
            return fail(error, "CCO1 bootstrap contains an invalid dependency transaction ID");
        }
        std::string* selected = nullptr;
        if (identity.kind == DisplayRecoveryKind::Topology) selected = &selection.topology_transaction_id;
        else if (identity.kind == DisplayRecoveryKind::PersistentMode) selected = &selection.persistent_mode_transaction_id;
        else return fail(error, "CCO1 bootstrap contains an unsupported dependency kind");
        if (!selected->empty())
            return fail(error, "CCO1 bootstrap contains more than one dependency of the same fixed journal kind");
        *selected = identity.transaction_id;
    }
    if (selection.topology_transaction_id.empty() && selection.persistent_mode_transaction_id.empty())
        return fail(error, "CCO1 bootstrap has no source dependency to reserve");

    reservation = DisplayDriverRecoveryReservation::prepare(bootstrap_plan.operation_id, selection, error);
    if (!reservation || !reservation->active()) return false;
    store = open_display_recovery_coordinator_store_readonly(*reservation, error);
    if (store == INVALID_HANDLE_VALUE) {
        reservation.reset();
        return false;
    }
    DisplayRecoveryCoordinatorJournal journal;
    if (!load_display_recovery_coordinator_store(*reservation, store, journal, error) ||
        journal.canonical_plan_bytes != bootstrap_plan_bytes) {
        if (error && error->empty()) *error = "CCO1 changed while its source reservation was being acquired; review it again";
        CloseHandle(store);
        store = INVALID_HANDLE_VALUE;
        reservation.reset();
        return false;
    }
    return true;
}

} // namespace

bool review_display_recovery_coordinator_plan(DisplayDriverRecoveryReservation& reservation,
    HANDLE store, DisplayRecoveryCoordinatorReview& review, std::string* error) {
    review = {};
    if (error) error->clear();
    DisplayRecoveryCoordinatorJournal journal;
    if (!load_display_recovery_coordinator_store(reservation, store, journal, error)) return false;
    DisplayRecoveryCoordinatorReview candidate;
    candidate.canonical_plan_sha256 = {};
    if (journal.canonical_plan_bytes.empty() ||
        !sha256(journal.canonical_plan_bytes.data(), journal.canonical_plan_bytes.size(), candidate.canonical_plan_sha256) ||
        !decode_display_recovery_coordinator_plan(journal.canonical_plan_bytes, candidate.plan, error))
        return fail(error, "cannot prepare a read-only review of the exact canonical CCO1 plan");
    candidate.canonical_plan_sha256_hex = hex_encode(candidate.canonical_plan_sha256.data(), candidate.canonical_plan_sha256.size());
    review = std::move(candidate);
    return true;
}

bool approve_display_recovery_coordinator_plan(DisplayDriverRecoveryReservation& reservation,
    HANDLE store, const std::string& confirmed_plan_sha256_hex,
    DisplayRecoveryCoordinatorApproval& approval, std::string* error) {
    approval = {};
    if (error) error->clear();
    DisplayRecoveryCoordinatorJournal journal;
    DisplayRecoveryCoordinatorReview review;
    if (!load_display_recovery_coordinator_store(reservation, store, journal, error) ||
        !review_display_recovery_coordinator_plan(reservation, store, review, error)) return false;
    if (!journal.records.empty()) return fail(error, "an operator decision must be recorded before any coordinator progress exists");
    if (confirmed_plan_sha256_hex != review.canonical_plan_sha256_hex)
        return fail(error, "operator confirmation must exactly match the full SHA-256 of the reviewed CCO1 bytes");
    DisplayUninstallDesktopContext context;
    std::string actor_sid;
    if (!current_approval_context(review.plan, context, actor_sid, error)) return false;

    const auto path = display_driver_recovery_coordinator_approval_path();
    if (path.empty() || !machine_state_directory_trusted(std::filesystem::path(path).parent_path().wstring(), error))
        return false;
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        return fail(error, "a CCOA1 approval already exists; decisions are immutable and cannot be replaced");
    const DWORD attributes_error = GetLastError();
    if (attributes_error != ERROR_FILE_NOT_FOUND && attributes_error != ERROR_PATH_NOT_FOUND)
        return fail(error, "cannot inspect the existing CCOA1 approval path");

    DisplayRecoveryCoordinatorApproval candidate;
    candidate.operation_id = review.plan.operation_id;
    candidate.source_decision_id = review.plan.source_decision_id;
    candidate.decision_id = review.plan.decision_id;
    candidate.administrator_sid = std::move(actor_sid);
    candidate.approved_at_utc = virtual_display_timestamp_utc();
    candidate.context = std::move(context);
    candidate.canonical_plan_sha256 = review.canonical_plan_sha256;
    std::vector<uint8_t> bytes;
    if (!encode_approval(candidate, bytes, error)) return false;

    std::wstring staged;
    HANDLE file = create_staged_machine_state_file(path, staged, error);
    if (file == INVALID_HANDLE_VALUE) return false;
    if (!write_file(file, bytes, error) || !FlushFileBuffers(file) ||
        !publish_staged_machine_state_file(file, staged, path, error)) {
        discard_staged_machine_state_file(file, staged);
        CloseHandle(file);
        return fail(error, "CCOA1 approval publication failed; preserve any final-path record");
    }
    std::vector<uint8_t> persisted;
    DisplayRecoveryCoordinatorApproval checked;
    const bool verified = machine_state_store_identity_matches(file, path, error) &&
        read_file(file, persisted, error) && persisted == bytes && decode_approval(persisted, checked, error);
    CloseHandle(file);
    if (!verified || checked.canonical_plan_sha256 != review.canonical_plan_sha256 ||
        checked.administrator_sid != candidate.administrator_sid)
        return fail(error, "published CCOA1 approval failed independent read-back verification; preserve it");
    approval = std::move(checked);
    return true;
}

bool validate_display_recovery_coordinator_approval(DisplayDriverRecoveryReservation& reservation,
    HANDLE store, DisplayRecoveryCoordinatorApproval& approval, std::string* error) {
    approval = {};
    if (error) error->clear();
    DisplayRecoveryCoordinatorReview review;
    if (!review_display_recovery_coordinator_plan(reservation, store, review, error)) return false;
    return load_approval_record(review, approval, error);
}

bool review_pending_display_recovery_coordinator_plan(
    DisplayRecoveryCoordinatorReview& review, std::string* error) {
    review = {};
    if (error) error->clear();
    std::unique_ptr<DisplayDriverRecoveryReservation> reservation;
    HANDLE store = INVALID_HANDLE_VALUE;
    std::vector<uint8_t> bootstrap_plan_bytes;
    if (!prepare_pending_review_session(reservation, store, bootstrap_plan_bytes, error)) return false;
    const bool reviewed = review_display_recovery_coordinator_plan(*reservation, store, review, error);
    CloseHandle(store);
    return reviewed;
}

bool approve_pending_display_recovery_coordinator_plan(
    const std::string& confirmed_plan_sha256_hex,
    DisplayRecoveryCoordinatorApproval& approval, std::string* error) {
    approval = {};
    if (error) error->clear();
    std::unique_ptr<DisplayDriverRecoveryReservation> reservation;
    HANDLE store = INVALID_HANDLE_VALUE;
    std::vector<uint8_t> bootstrap_plan_bytes;
    if (!prepare_pending_review_session(reservation, store, bootstrap_plan_bytes, error)) return false;
    const bool approved = approve_display_recovery_coordinator_plan(*reservation, store,
        confirmed_plan_sha256_hex, approval, error);
    CloseHandle(store);
    return approved;
}

} // namespace chast
