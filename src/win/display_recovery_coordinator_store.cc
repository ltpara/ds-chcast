#define NOMINMAX
#include "win/display_recovery_coordinator_store.h"
#include "win/display_recovery_coordinator_approval.h"
#include "win/display_driver_pending.h"
#include "win/machine_state_file_store.h"
#include "chast/machine_state_security.h"
#include <algorithm>
#include <filesystem>
#include <mutex>

namespace chast {
namespace {
bool fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}

bool administrator(std::string* error) {
    if (!process_is_elevated_administrator())
        return fail(error, "an elevated administrator is required to access the recovery coordinator journal");
    return true;
}

bool same_binding(const DisplayDriverRecoveryBinding& left, const DisplayDriverRecoveryBinding& right) {
    return left.operation_id == right.operation_id &&
        left.authorization.decision_id == right.authorization.decision_id &&
        left.authorization.actor_sid == right.authorization.actor_sid &&
        left.authorization.acknowledged_at == right.authorization.acknowledged_at &&
        left.compensation_sequence == right.compensation_sequence && left.recovery == right.recovery;
}

bool plan_matches_reservation(DisplayDriverRecoveryReservation& reservation,
    const DisplayRecoveryCoordinatorPlan& plan, std::string* error) {
    if (!reservation.active() || plan.operation_id != reservation.lifecycle().operation_id ||
        plan.source_decision_id != reservation.compensation().authorization.decision_id ||
        plan.sources.size() != reservation.dependencies().size())
        return fail(error, "CCO1 plan does not cover the active reservation's exact source set and decision");
    std::vector<bool> matched(reservation.dependencies().size(), false);
    for (const auto& source : plan.sources) {
        bool found = false;
        for (size_t i = 0; i < reservation.dependencies().size(); ++i) {
            if (!matched[i] && same_binding(source.binding, reservation.dependencies()[i])) {
                matched[i] = true;
                found = true;
                break;
            }
        }
        if (!found) return fail(error, "CCO1 source binding is not an exact dependency held by this reservation");
    }
    return true;
}

bool read_bytes(HANDLE file, std::vector<uint8_t>& bytes, std::string* error) {
    bytes.clear();
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
        static_cast<uint64_t>(size.QuadPart) > kDisplayRecoveryCoordinatorMaxJournalBytes)
        return fail(error, "recovery coordinator journal size is invalid or exceeds its bound");
    bytes.resize(static_cast<size_t>(size.QuadPart));
    LARGE_INTEGER beginning{};
    if (!SetFilePointerEx(file, beginning, nullptr, FILE_BEGIN))
        return fail(error, "cannot seek to the start of the recovery coordinator journal");
    size_t offset = 0;
    while (offset < bytes.size()) {
        const DWORD request = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset, 64 * 1024));
        DWORD read = 0;
        if (!ReadFile(file, bytes.data() + offset, request, &read, nullptr) || !read || read > request)
            return fail(error, "cannot read the complete recovery coordinator journal");
        offset += read;
    }
    return true;
}

bool valid_store_handle(HANDLE file, std::string* error) {
    const auto path = display_driver_recovery_coordinator_pending_path();
    if (path.empty() || !machine_state_store_identity_matches(file, path, error))
        return fail(error, "recovery coordinator handle is not the fixed trusted pending file");
    return true;
}

bool write_all(HANDLE file, const uint8_t* data, size_t size, std::string* error) {
    if ((!data && size) || size > MAXDWORD)
        return fail(error, "recovery coordinator write is outside its bounds");
    DWORD written = 0;
    if (!WriteFile(file, data, static_cast<DWORD>(size), &written, nullptr) || written != size)
        return fail(error, "recovery coordinator write was incomplete; preserve the pending journal");
    return true;
}
} // namespace

HANDLE create_display_recovery_coordinator_store(DisplayDriverRecoveryReservation& reservation,
    const std::vector<uint8_t>& plan_bytes, std::string* error) {
    if (error) error->clear();
    if (!administrator(error)) return INVALID_HANDLE_VALUE;
    const auto path = display_driver_recovery_coordinator_pending_path();
    const auto approval_path = display_driver_recovery_coordinator_approval_path();
    if (path.empty() || !machine_state_directory_trusted(std::filesystem::path(path).parent_path().wstring(), error))
        return INVALID_HANDLE_VALUE;
    if (approval_path.empty()) {
        fail(error, "cannot resolve the fixed CCOA1 approval path");
        return INVALID_HANDLE_VALUE;
    }
    if (GetFileAttributesW(approval_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        fail(error, "an orphaned or existing CCOA1 approval prevents publishing a new coordinator plan");
        return INVALID_HANDLE_VALUE;
    }
    const DWORD approval_error = GetLastError();
    if (approval_error != ERROR_FILE_NOT_FOUND && approval_error != ERROR_PATH_NOT_FOUND) {
        fail(error, "cannot inspect the CCOA1 approval path before publishing a coordinator plan");
        return INVALID_HANDLE_VALUE;
    }
    DisplayRecoveryCoordinatorJournal journal;
    std::vector<uint8_t> bytes;
    if (!create_display_recovery_coordinator_journal(plan_bytes, journal, error) ||
        !encode_display_recovery_coordinator_journal(journal, bytes, error)) return INVALID_HANDLE_VALUE;
    DisplayRecoveryCoordinatorPlan plan;
    if (!decode_display_recovery_coordinator_plan(plan_bytes, plan, error) ||
        !plan_matches_reservation(reservation, plan, error)) return INVALID_HANDLE_VALUE;
    std::wstring staged;
    HANDLE file = create_staged_machine_state_file(path, staged, error);
    if (file == INVALID_HANDLE_VALUE) return file;
    if (!write_all(file, bytes.data(), bytes.size(), error) || !FlushFileBuffers(file) ||
        !publish_staged_machine_state_file(file, staged, path, error)) {
        discard_staged_machine_state_file(file, staged);
        CloseHandle(file);
        return INVALID_HANDLE_VALUE;
    }
    return file;
}

HANDLE open_display_recovery_coordinator_store(DisplayDriverRecoveryReservation& reservation,
    std::string* error) {
    if (error) error->clear();
    if (!administrator(error)) return INVALID_HANDLE_VALUE;
    const auto path = display_driver_recovery_coordinator_pending_path();
    if (path.empty() || !machine_state_directory_trusted(std::filesystem::path(path).parent_path().wstring(), error))
        return INVALID_HANDLE_VALUE;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error) *error = "cannot exclusively reopen the recovery coordinator journal (Windows error " +
            std::to_string(GetLastError()) + ")";
        return file;
    }
    DisplayRecoveryCoordinatorJournal ignored;
    if (!valid_store_handle(file, error) ||
        !load_display_recovery_coordinator_store(reservation, file, ignored, error)) {
        CloseHandle(file);
        return INVALID_HANDLE_VALUE;
    }
    return file;
}

HANDLE open_display_recovery_coordinator_store_readonly(DisplayDriverRecoveryReservation& reservation,
    std::string* error) {
    if (error) error->clear();
    if (!administrator(error)) return INVALID_HANDLE_VALUE;
    const auto path = display_driver_recovery_coordinator_pending_path();
    if (path.empty() || !machine_state_directory_trusted(std::filesystem::path(path).parent_path().wstring(), error))
        return INVALID_HANDLE_VALUE;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error) *error = "cannot exclusively open the recovery coordinator journal for read-only review (Windows error " +
            std::to_string(GetLastError()) + ")";
        return file;
    }
    DisplayRecoveryCoordinatorJournal ignored;
    if (!valid_store_handle(file, error) ||
        !load_display_recovery_coordinator_store(reservation, file, ignored, error)) {
        CloseHandle(file);
        return INVALID_HANDLE_VALUE;
    }
    return file;
}

bool read_display_recovery_coordinator_plan_bootstrap(DisplayRecoveryCoordinatorPlan& plan,
    std::vector<uint8_t>& canonical_plan_bytes, std::string* error) {
    plan = {};
    canonical_plan_bytes.clear();
    if (error) error->clear();
    if (!administrator(error)) return false;
    const auto path = display_driver_recovery_coordinator_pending_path();
    if (path.empty() || !machine_state_directory_trusted(std::filesystem::path(path).parent_path().wstring(), error))
        return false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error) *error = "cannot open the fixed recovery coordinator journal for dependency discovery (Windows error " +
            std::to_string(GetLastError()) + ")";
        return false;
    }
    std::vector<uint8_t> bytes;
    DisplayRecoveryCoordinatorJournal journal;
    DisplayRecoveryCoordinatorPlan candidate;
    const bool valid = valid_store_handle(file, error) && read_bytes(file, bytes, error) &&
        decode_display_recovery_coordinator_journal(bytes, journal, error) &&
        decode_display_recovery_coordinator_plan(journal.canonical_plan_bytes, candidate, error);
    CloseHandle(file);
    if (!valid) {
        if (error && error->empty()) *error = "the fixed coordinator journal has no valid canonical CCO1 plan";
        return false;
    }
    canonical_plan_bytes = journal.canonical_plan_bytes;
    plan = std::move(candidate);
    return true;
}

bool load_display_recovery_coordinator_store(DisplayDriverRecoveryReservation& reservation, HANDLE file,
    DisplayRecoveryCoordinatorJournal& journal, std::string* error) {
    journal = {};
    if (error) error->clear();
    if (!administrator(error) || !valid_store_handle(file, error)) return false;
    std::vector<uint8_t> bytes;
    if (!read_bytes(file, bytes, error)) return false;
    if (!decode_display_recovery_coordinator_journal(bytes, journal, error)) {
        journal = {};
        return fail(error, "recovery coordinator journal is damaged or has an incomplete tail; preserve it and do not continue");
    }
    DisplayRecoveryCoordinatorPlan plan;
    return decode_display_recovery_coordinator_plan(journal.canonical_plan_bytes, plan, error) &&
        plan_matches_reservation(reservation, plan, error);
}

bool append_display_recovery_coordinator_store(DisplayDriverRecoveryReservation& reservation, HANDLE file,
    DisplayRecoveryCoordinatorRecordKind kind, uint32_t action_id,
    const std::vector<uint8_t>& payload, std::string* error) {
    static std::mutex append_mutex;
    std::lock_guard lock(append_mutex);
    if (error) error->clear();
    if (!administrator(error) || !valid_store_handle(file, error)) return false;
    DisplayRecoveryCoordinatorJournal current;
    if (!load_display_recovery_coordinator_store(reservation, file, current, error)) return false;
    DisplayRecoveryCoordinatorApproval approval;
    if (!validate_display_recovery_coordinator_approval(reservation, file, approval, error)) return false;
    std::vector<uint8_t> previous_bytes;
    if (!encode_display_recovery_coordinator_journal(current, previous_bytes, error) ||
        !append_display_recovery_coordinator_record(current, kind, action_id, payload, error)) return false;
    std::vector<uint8_t> next_bytes;
    if (!encode_display_recovery_coordinator_journal(current, next_bytes, error) ||
        next_bytes.size() <= previous_bytes.size() ||
        !std::equal(previous_bytes.begin(), previous_bytes.end(), next_bytes.begin()))
        return fail(error, "new recovery coordinator record is not a strict append to the existing bytes");
    LARGE_INTEGER end{};
    if (!SetFilePointerEx(file, end, nullptr, FILE_END))
        return fail(error, "cannot seek to append the recovery coordinator record");
    if (!write_all(file, next_bytes.data() + previous_bytes.size(),
            next_bytes.size() - previous_bytes.size(), error)) return false;
    if (!FlushFileBuffers(file))
        return fail(error, "recovery coordinator append flush failed; preserve the pending journal and inspect it read-only");
    std::vector<uint8_t> persisted;
    DisplayRecoveryCoordinatorJournal verified;
    if (!read_bytes(file, persisted, error) || persisted != next_bytes ||
        !decode_display_recovery_coordinator_journal(persisted, verified, error))
        return fail(error, "recovery coordinator append could not be independently read back; preserve pending state");
    return true;
}

} // namespace chast
