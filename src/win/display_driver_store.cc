#include "win/display_driver_store.h"
#include "win/display_driver_lifecycle_store.h"
#include "chast/machine_state_security.h"
#include <bcrypt.h>
#include <objbase.h>
#include <shlobj.h>
#include <sddl.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <vector>

namespace chast {
std::wstring display_driver_program_data_directory() {
#if defined(CHAST_DISPLAY_DRIVER_TEST_ROOT)
    wchar_t buffer[32768]{};
    const auto size = GetEnvironmentVariableW(L"ProgramData", buffer, static_cast<DWORD>(std::size(buffer)));
    return size && size < std::size(buffer) ? std::wstring(buffer, size) : std::wstring();
#else
    PWSTR known = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DEFAULT, nullptr, &known)) || !known) return {};
    std::wstring result(known);
    CoTaskMemFree(known);
    return result;
#endif
}

namespace driver_store_detail {
constexpr UINT kMagicV1 = 0x43445031; // CDP1: effect journal only.
constexpr UINT kMagicV2 = 0x43445032; // CDP2: effect plus install ownership metadata.
constexpr UINT kMagicV3 = 0x43445033; // CDP3 adds audited install and uninstall recovery decisions.
constexpr UINT kMagic = 0x43445034; // CDP4 binds lifecycle commands to their CDL1 operation ID.
constexpr UINT kAckUnchangedInstall = 1;
constexpr UINT kAckUnknownUninstall = 2;
constexpr size_t kTextBytes = 4096;
constexpr size_t kSidBytes = 256;

struct InstallFields {
    UINT present = 0;
    UINT previous_present = 0;
    char transaction_id[65]{};
    char package_sha256[65]{};
    char previous_record_json[kTextBytes]{};
    char resulting_record_json[kTextBytes]{};
};

struct AcknowledgmentFields {
    UINT kind = 0; // 1: unchanged install; 2: reviewed unknown uninstall command.
    char decision_id[33]{};
    char actor_sid[kSidBytes]{};
    char acknowledged_at[32]{};
};

struct FrameV1 {
    UINT magic = kMagicV1, bytes = sizeof(FrameV1);
    uint64_t sequence = 0;
    DisplayDriverEffectJournal journal;
    uint64_t checksum = 0;
};

struct FrameV2 {
    UINT magic = kMagicV2, bytes = sizeof(FrameV2);
    uint64_t sequence = 0;
    DisplayDriverEffectJournal journal;
    InstallFields install;
    uint64_t checksum = 0;
};

struct FrameV3 {
    UINT magic = kMagicV3, bytes = sizeof(FrameV3);
    uint64_t sequence = 0;
    DisplayDriverEffectJournal journal;
    InstallFields install;
    AcknowledgmentFields acknowledgment;
    uint64_t checksum = 0;
};

struct Frame {
    UINT magic = kMagic, bytes = sizeof(Frame);
    uint64_t sequence = 0;
    DisplayDriverEffectJournal journal;
    InstallFields install;
    AcknowledgmentFields acknowledgment;
    char lifecycle_operation_id[33]{};
    uint64_t checksum = 0;
};

bool fail(std::string* error, const char* text) {
    if (error) *error = text;
    return false;
}

class DriverStoreGate {
public:
    ~DriverStoreGate() { if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_); }
    bool acquire(const std::wstring& directory, std::string* error) {
        if (!machine_state_directory_trusted(directory, error)) return false;
        const auto path = (std::filesystem::path(directory) / L"display-driver.transaction-gate").wstring();
        for (unsigned attempt = 0; attempt != 200; ++attempt) {
            file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | READ_CONTROL | WRITE_DAC | WRITE_OWNER,
                0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH,
                nullptr);
            if (file_ != INVALID_HANDLE_VALUE) {
                const DWORD result = GetLastError();
                BY_HANDLE_FILE_INFORMATION info{};
                const bool valid = GetFileType(file_) == FILE_TYPE_DISK && GetFileInformationByHandle(file_, &info) &&
                    !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
                    info.nNumberOfLinks == 1 && (result == ERROR_ALREADY_EXISTS
                        ? machine_state_file_handle_trusted(file_, error)
                        : harden_machine_state_file_handle(file_, path, error));
                if (valid) return true;
                CloseHandle(file_); file_ = INVALID_HANDLE_VALUE;
                return false;
            }
            const DWORD code = GetLastError();
            if (code != ERROR_SHARING_VIOLATION && code != ERROR_LOCK_VIOLATION) break;
            Sleep(10);
        }
        return fail(error, "cannot acquire the durable driver transaction gate");
    }
private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
};

bool copy_text(char* destination, size_t capacity, const std::string& source) {
    if (source.size() >= capacity) return false;
    std::memcpy(destination, source.data(), source.size());
    destination[source.size()] = '\0';
    return true;
}

bool valid_hex(const std::string& value, size_t length) {
    return value.size() == length && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    });
}

bool metadata_valid(const DisplayDriverInstallMetadata& metadata) {
    if (!valid_hex(metadata.transaction_id, 32) || !valid_hex(metadata.package_sha256, 64) ||
        metadata.resulting_record_json.empty() || metadata.resulting_record_json.size() >= kTextBytes ||
        (metadata.previous_present && (metadata.previous_record_json.empty() ||
            metadata.previous_record_json.size() >= kTextBytes)) ||
        (!metadata.previous_present && !metadata.previous_record_json.empty())) return false;

    VirtualDisplayInstallRecord resulting;
    std::string error;
    if (!parse_virtual_display_install_json(metadata.resulting_record_json, &resulting, &error) ||
        !resulting.owned || resulting.transaction_id != metadata.transaction_id ||
        resulting.package_sha256 != metadata.package_sha256 ||
        virtual_display_install_json(resulting) != metadata.resulting_record_json) return false;
    if (metadata.previous_present) {
        VirtualDisplayInstallRecord previous;
        if (!parse_virtual_display_install_json(metadata.previous_record_json, &previous, &error) ||
            virtual_display_install_json(previous) != metadata.previous_record_json) return false;
    }
    return true;
}

bool acknowledgment_valid(const AcknowledgmentFields& fields,
    const DisplayDriverEffectJournal& journal) {
    if (!fields.kind) {
        const AcknowledgmentFields empty{};
        return std::memcmp(&fields, &empty, sizeof(fields)) == 0;
    }
    const bool eligible_execution = fields.kind == kAckUnchangedInstall
        ? journal.action == DisplayDriverAction::Install && journal.execution == 1
        : fields.kind == kAckUnknownUninstall &&
            (journal.action == DisplayDriverAction::Stop || journal.action == DisplayDriverAction::Remove) &&
            (journal.execution == 1 || journal.execution == 3);
    if (!eligible_execution || journal.outcome != 0 ||
        !std::memchr(fields.decision_id, 0, sizeof(fields.decision_id)) ||
        !std::memchr(fields.actor_sid, 0, sizeof(fields.actor_sid)) ||
        !std::memchr(fields.acknowledged_at, 0, sizeof(fields.acknowledged_at))) return false;
    const std::string id = fields.decision_id;
    const std::string sid = fields.actor_sid;
    const std::string time = fields.acknowledged_at;
    const bool timestamp_valid = time.size() == 20 && time[4] == '-' && time[7] == '-' &&
        time[10] == 'T' && time[13] == ':' && time[16] == ':' && time[19] == 'Z' &&
        std::all_of(time.begin(), time.end(), [](unsigned char c) {
            return (c >= '0' && c <= '9') || c == '-' || c == 'T' || c == ':' || c == 'Z';
        });
    if (!valid_hex(id, 32) || !sid.starts_with("S-") || sid.empty() || !timestamp_valid) return false;
    VirtualDisplayProbe before, after;
    if (!unpack_display_inventory(journal.before, before) ||
        !unpack_display_inventory(journal.after, after)) return false;
    if (fields.kind == kAckUnchangedInstall)
        return journal.action == DisplayDriverAction::Install &&
            same_virtual_display_inventory(before, after) &&
            !before.adapter_present && !before.service_registered;
    if (journal.action != DisplayDriverAction::Stop && journal.action != DisplayDriverAction::Remove)
        return false;
    const auto subset = [](const auto& current, const auto& original) {
        return std::includes(original.begin(), original.end(), current.begin(), current.end());
    };
    if (!subset(after.monitor_instances, before.monitor_instances) ||
        (after.service_registered && !before.service_registered)) return false;
    return journal.action == DisplayDriverAction::Stop
        ? after.adapter_instances == before.adapter_instances &&
            after.service_registered == before.service_registered
        : subset(after.adapter_instances, before.adapter_instances);
}

bool lifecycle_id_valid(const Frame& frame) {
    if (!std::memchr(frame.lifecycle_operation_id, 0, sizeof(frame.lifecycle_operation_id))) return false;
    const std::string id = frame.lifecycle_operation_id;
    if (id.empty()) return frame.acknowledgment.kind != kAckUnknownUninstall;
    return (frame.journal.action == DisplayDriverAction::Stop ||
            frame.journal.action == DisplayDriverAction::Remove) && valid_hex(id, 32);
}

bool pack_acknowledgment(const DisplayDriverRecoveryAcknowledgment& acknowledgment,
    const DisplayDriverEffectJournal& journal, AcknowledgmentFields& fields, UINT kind) {
    if (!valid_hex(acknowledgment.decision_id, 32) || acknowledgment.actor_sid.empty() ||
        acknowledgment.acknowledged_at.empty()) return false;
    fields.kind = kind;
    if (!copy_text(fields.decision_id, sizeof(fields.decision_id), acknowledgment.decision_id) ||
        !copy_text(fields.actor_sid, sizeof(fields.actor_sid), acknowledgment.actor_sid) ||
        !copy_text(fields.acknowledged_at, sizeof(fields.acknowledged_at), acknowledgment.acknowledged_at)) return false;
    return acknowledgment_valid(fields, journal);
}

bool unpack_acknowledgment(const AcknowledgmentFields& fields,
    const DisplayDriverEffectJournal& journal, DisplayDriverRecoveryAcknowledgment& acknowledgment,
    bool* present) {
    if (!fields.kind) {
        const AcknowledgmentFields empty{};
        if (std::memcmp(&fields, &empty, sizeof(fields))) return false;
        acknowledgment = {};
        if (present) *present = false;
        return true;
    }
    if (!acknowledgment_valid(fields, journal)) return false;
    acknowledgment.decision_id = fields.decision_id;
    acknowledgment.kind = fields.kind;
    acknowledgment.actor_sid = fields.actor_sid;
    acknowledgment.acknowledged_at = fields.acknowledged_at;
    if (present) *present = true;
    return true;
}

bool pack_install(const DisplayDriverInstallMetadata* metadata, InstallFields& fields) {
    if (!metadata) return true;
    if (!metadata_valid(*metadata)) return false;
    fields.present = 1;
    fields.previous_present = metadata->previous_present ? 1 : 0;
    return copy_text(fields.transaction_id, sizeof(fields.transaction_id), metadata->transaction_id) &&
        copy_text(fields.package_sha256, sizeof(fields.package_sha256), metadata->package_sha256) &&
        copy_text(fields.previous_record_json, sizeof(fields.previous_record_json), metadata->previous_record_json) &&
        copy_text(fields.resulting_record_json, sizeof(fields.resulting_record_json), metadata->resulting_record_json);
}

bool unpack_install(const InstallFields& fields, DisplayDriverInstallMetadata& metadata, bool* present) {
    if (fields.present > 1 || fields.previous_present > 1) return false;
    if (!fields.present) {
        const InstallFields empty{};
        if (std::memcmp(&fields, &empty, sizeof(fields))) return false;
        metadata = {};
        if (present) *present = false;
        return true;
    }
    if (!std::memchr(fields.transaction_id, 0, sizeof(fields.transaction_id)) ||
        !std::memchr(fields.package_sha256, 0, sizeof(fields.package_sha256)) ||
        !std::memchr(fields.previous_record_json, 0, sizeof(fields.previous_record_json)) ||
        !std::memchr(fields.resulting_record_json, 0, sizeof(fields.resulting_record_json))) return false;
    metadata.transaction_id = fields.transaction_id;
    metadata.package_sha256 = fields.package_sha256;
    metadata.previous_present = fields.previous_present != 0;
    metadata.previous_record_json = fields.previous_record_json;
    metadata.resulting_record_json = fields.resulting_record_json;
    if (present) *present = true;
    return metadata_valid(metadata);
}

template <typename Record>
uint64_t hash_record(const Record& frame) {
    uint64_t value = 14695981039346656037ull;
    const auto* bytes = reinterpret_cast<const unsigned char*>(&frame);
    for (size_t i = 0; i < offsetof(Record, checksum); ++i) {
        value ^= bytes[i];
        value *= 1099511628211ull;
    }
    return value;
}
uint64_t hash(const Frame& frame) { return hash_record(frame); }

bool regular(HANDLE file, std::string* error) {
    BY_HANDLE_FILE_INFORMATION info{};
    return (GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        info.nNumberOfLinks == 1 && machine_state_file_handle_trusted(file, error)) ||
        fail(error, "driver journal is not a protected regular file");
}

bool valid(DisplayDriverEffectJournal journal) {
    if (!valid_display_driver_effect(journal)) return false;
    VirtualDisplayProbe before;
    if (!unpack_display_inventory(journal.before, before)) return false;
    DisplayDriverEffectJournal baseline;
    if (!prepare_display_driver_effect(baseline, {journal.action, before}, nullptr)) return false;
    if (journal.outcome == 1) return journal.execution == 2;
    if (journal.outcome == 2) {
        VirtualDisplayProbe after;
        return journal.execution == 3 && unpack_display_inventory(journal.after, after) &&
            display_driver_effect_ready(journal, nullptr, [&] { return after; },
                [](const auto&, std::string*) { return true; });
    }
    return journal.execution == 0 || journal.execution == 1 || journal.execution == 3;
}

bool follows(const DisplayDriverEffectJournal& old, const DisplayDriverEffectJournal& next) {
    if (old.action != next.action || std::memcmp(&old.before, &next.before, sizeof(old.before)) || old.outcome)
        return false;
    if (next.execution == 2 && next.outcome == 1) return old.execution == 0 || old.execution == 1;
    if (next.execution == 1 && !next.outcome) return old.execution == 0;
    if (next.execution == 3 && !next.outcome) return old.execution == 1;
    return next.execution == 3 && next.outcome == 2 && old.execution == 3;
}

bool follows_acknowledgment(const Frame& old, const Frame& next) {
    if (old.acknowledgment.kind ||
        (next.acknowledgment.kind != kAckUnchangedInstall &&
         next.acknowledgment.kind != kAckUnknownUninstall) ||
        (old.journal.execution != 1 && old.journal.execution != 3) || old.journal.outcome != 0 ||
        next.journal.action != old.journal.action || next.journal.execution != old.journal.execution ||
        next.journal.outcome != 0 ||
        std::memcmp(&old.journal.before, &next.journal.before, sizeof(old.journal.before)) ||
        std::memcmp(&old.install, &next.install, sizeof(old.install)) ||
        std::memcmp(old.lifecycle_operation_id, next.lifecycle_operation_id,
            sizeof(old.lifecycle_operation_id))) return false;
    VirtualDisplayProbe before, after;
    if (!unpack_display_inventory(next.journal.before, before) ||
        !unpack_display_inventory(next.journal.after, after)) return false;
    if (next.acknowledgment.kind == kAckUnchangedInstall)
        return old.journal.action == DisplayDriverAction::Install &&
            !before.adapter_present && !before.service_registered &&
            same_virtual_display_inventory(before, after);
    return (old.journal.action == DisplayDriverAction::Stop ||
            old.journal.action == DisplayDriverAction::Remove) &&
        (old.journal.execution == 1 || old.journal.execution == 3) &&
        next.journal.execution == old.journal.execution &&
        acknowledgment_valid(next.acknowledgment, next.journal);
}

bool read(HANDLE file, Frame& last, uint64_t& count, std::string* error,
    bool allow_empty = false, UINT* format = nullptr) {
    if (!regular(file, error)) return false;
    LARGE_INTEGER size{}, start{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
        (!size.QuadPart && !allow_empty))
        return fail(error, "driver journal is incomplete or oversized");
    UINT selected_format = kMagic;
    size_t frame_size = sizeof(Frame);
    if (size.QuadPart) {
        UINT header[2]{};
        DWORD header_bytes = 0;
        if (!SetFilePointerEx(file, start, nullptr, FILE_BEGIN) ||
            !ReadFile(file, header, sizeof(header), &header_bytes, nullptr) ||
            header_bytes != sizeof(header))
            return fail(error, "driver journal header is incomplete");
        if (header[0] == kMagic && header[1] == sizeof(Frame)) {
            selected_format = kMagic;
            frame_size = sizeof(Frame);
        } else if (header[0] == kMagicV3 && header[1] == sizeof(FrameV3)) {
            selected_format = kMagicV3;
            frame_size = sizeof(FrameV3);
        } else if (header[0] == kMagicV2 && header[1] == sizeof(FrameV2)) {
            selected_format = kMagicV2;
            frame_size = sizeof(FrameV2);
        } else if (header[0] == kMagicV1 && header[1] == sizeof(FrameV1)) {
            selected_format = kMagicV1;
            frame_size = sizeof(FrameV1);
        } else {
            return fail(error, "driver journal format or frame size is unsupported");
        }
    }
    if (size.QuadPart > static_cast<LONGLONG>(4 * frame_size) ||
        size.QuadPart % static_cast<LONGLONG>(frame_size) ||
        !SetFilePointerEx(file, start, nullptr, FILE_BEGIN))
        return fail(error, "driver journal is incomplete or oversized");
    count = static_cast<uint64_t>(size.QuadPart / static_cast<LONGLONG>(frame_size));
    for (uint64_t i = 0; i < count; ++i) {
        Frame frame{};
        DWORD bytes = 0;
        DisplayDriverInstallMetadata metadata;
        DisplayDriverRecoveryAcknowledgment acknowledgment;
        bool has_acknowledgment = false;
        bool record_valid = false;
        if (selected_format == kMagic) {
            record_valid = ReadFile(file, &frame, sizeof(frame), &bytes, nullptr) &&
                bytes == sizeof(frame) && frame.magic == kMagic && frame.bytes == sizeof(Frame) &&
                frame.sequence == i + 1 && frame.checksum == hash(frame);
        } else if (selected_format == kMagicV3) {
            FrameV3 legacy{};
            record_valid = ReadFile(file, &legacy, sizeof(legacy), &bytes, nullptr) &&
                bytes == sizeof(legacy) && legacy.magic == kMagicV3 &&
                legacy.bytes == sizeof(FrameV3) && legacy.sequence == i + 1 &&
                legacy.checksum == hash_record(legacy);
            if (record_valid) {
                frame.sequence = legacy.sequence;
                frame.journal = legacy.journal;
                frame.install = legacy.install;
                frame.acknowledgment = legacy.acknowledgment;
            }
        } else if (selected_format == kMagicV2) {
            FrameV2 legacy{};
            record_valid = ReadFile(file, &legacy, sizeof(legacy), &bytes, nullptr) &&
                bytes == sizeof(legacy) && legacy.magic == kMagicV2 &&
                legacy.bytes == sizeof(FrameV2) && legacy.sequence == i + 1 &&
                legacy.checksum == hash_record(legacy);
            if (record_valid) {
                frame.sequence = legacy.sequence;
                frame.journal = legacy.journal;
                frame.install = legacy.install;
            }
        } else {
            FrameV1 legacy{};
            record_valid = ReadFile(file, &legacy, sizeof(legacy), &bytes, nullptr) &&
                bytes == sizeof(legacy) && legacy.magic == kMagicV1 &&
                legacy.bytes == sizeof(FrameV1) && legacy.sequence == i + 1 &&
                legacy.checksum == hash_record(legacy);
            if (record_valid) {
                frame.sequence = legacy.sequence;
                frame.journal = legacy.journal;
            }
        }
        const bool uninstall_action = frame.journal.action == DisplayDriverAction::Stop ||
            frame.journal.action == DisplayDriverAction::Remove;
        if (!record_valid || !valid(frame.journal) || !lifecycle_id_valid(frame) ||
            (selected_format == kMagic && uninstall_action && !frame.lifecycle_operation_id[0]) ||
            !unpack_install(frame.install, metadata, nullptr) ||
            !unpack_acknowledgment(frame.acknowledgment, frame.journal, acknowledgment,
                &has_acknowledgment) ||
            (i == 0 ? frame.journal.execution != 0 || frame.journal.outcome != 0 || has_acknowledgment :
                (has_acknowledgment ? i + 1 != count || !follows_acknowledgment(last, frame) :
                    last.acknowledgment.kind || !follows(last.journal, frame.journal) ||
                    std::memcmp(&last.install, &frame.install, sizeof(frame.install)) ||
                    std::memcmp(last.lifecycle_operation_id, frame.lifecycle_operation_id,
                        sizeof(frame.lifecycle_operation_id)))) )
            return fail(error, "driver journal record or transition is invalid");
        last = frame;
    }
    if (format) *format = selected_format;
    return true;
}

bool validate_lifecycle_binding(const Frame& frame, std::string* error) {
    const auto action = frame.journal.action;
    if (action != DisplayDriverAction::Stop && action != DisplayDriverAction::Remove)
        return frame.lifecycle_operation_id[0] == '\0' ||
            fail(error, "non-uninstall driver journal contains a lifecycle operation identity");

    const std::string operation_id = frame.lifecycle_operation_id;
    const auto lifecycle_path = display_driver_lifecycle_pending_path();
    const DWORD attributes = GetFileAttributesW(lifecycle_path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            if (operation_id.empty()) return true; // Legacy standalone command with no lifecycle owner.
            return fail(error, "the command names an uninstall lifecycle that is no longer pending");
        }
        return fail(error, "cannot inspect the uninstall lifecycle named by the driver command");
    }
    if (operation_id.empty())
        return fail(error, "legacy uninstall command has no durable lifecycle identity; refusing to guess its owner");
    return validate_display_driver_lifecycle_reference(lifecycle_path, operation_id, action, error);
}

bool append_frame(HANDLE file, UINT format, const Frame& frame, std::string* error) {
    DWORD bytes = 0;
    BOOL written = FALSE;
    if (format == kMagic) {
        written = WriteFile(file, &frame, sizeof(frame), &bytes, nullptr);
        if (!written || bytes != sizeof(frame) || !FlushFileBuffers(file))
            return fail(error, "cannot flush the driver journal; display changes remain blocked");
        return true;
    }
    if (format == kMagicV3) {
        FrameV3 legacy{};
        legacy.sequence = frame.sequence;
        legacy.journal = frame.journal;
        legacy.install = frame.install;
        legacy.acknowledgment = frame.acknowledgment;
        legacy.checksum = hash_record(legacy);
        written = WriteFile(file, &legacy, sizeof(legacy), &bytes, nullptr);
        if (!written || bytes != sizeof(legacy) || !FlushFileBuffers(file))
            return fail(error, "cannot flush the CDP3 driver journal; display changes remain blocked");
        return true;
    }
    if (format == kMagicV2) {
        FrameV2 legacy{};
        legacy.sequence = frame.sequence;
        legacy.journal = frame.journal;
        legacy.install = frame.install;
        legacy.checksum = hash_record(legacy);
        written = WriteFile(file, &legacy, sizeof(legacy), &bytes, nullptr);
        if (!written || bytes != sizeof(legacy) || !FlushFileBuffers(file))
            return fail(error, "cannot flush the legacy driver journal; display changes remain blocked");
        return true;
    }
    if (format == kMagicV1) {
        FrameV1 legacy{};
        legacy.sequence = frame.sequence;
        legacy.journal = frame.journal;
        legacy.checksum = hash_record(legacy);
        written = WriteFile(file, &legacy, sizeof(legacy), &bytes, nullptr);
        if (!written || bytes != sizeof(legacy) || !FlushFileBuffers(file))
            return fail(error, "cannot flush the legacy driver journal; display changes remain blocked");
        return true;
    }
    return fail(error, "cannot append to an unsupported driver journal format");
}

std::wstring path_of(HANDLE file) {
    constexpr DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
    const DWORD required = GetFinalPathNameByHandleW(file, nullptr, 0, flags);
    if (!required) return {};
    std::vector<wchar_t> path(static_cast<size_t>(required) + 1);
    const DWORD size = GetFinalPathNameByHandleW(file, path.data(), static_cast<DWORD>(path.size()), flags);
    return size && size < path.size() ? std::wstring(path.data(), size) : std::wstring();
}

bool path_matches(HANDLE file, const std::wstring& expected, std::string* error) {
    auto actual = path_of(file);
    const DWORD required = GetFullPathNameW(expected.c_str(), 0, nullptr, nullptr);
    if (actual.empty() || !required) return fail(error, "cannot verify the staged driver journal path");
    std::vector<wchar_t> full(static_cast<size_t>(required) + 1);
    const DWORD size = GetFullPathNameW(expected.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (!size || size >= full.size()) return fail(error, "cannot verify the staged driver journal path");
    std::wstring wanted(full.data(), size);
    const auto strip = [](std::wstring& value) {
        if (value.starts_with(L"\\\\?\\UNC\\")) value = L"\\\\" + value.substr(8);
        else if (value.starts_with(L"\\\\?\\")) value.erase(0, 4);
    };
    strip(actual); strip(wanted);
    return CompareStringOrdinal(actual.c_str(), -1, wanted.c_str(), -1, TRUE) == CSTR_EQUAL &&
        machine_state_file_handle_trusted(file, error);
}

HANDLE create_staged_store_file(const std::wstring& destination, std::wstring& staged, std::string* error) {
    const auto directory = std::filesystem::path(destination).parent_path().wstring();
    if (!machine_state_directory_trusted(directory, error)) return INVALID_HANDLE_VALUE;
    static constexpr wchar_t hex[] = L"0123456789abcdef";
    for (unsigned attempt = 0; attempt != 8; ++attempt) {
        std::array<BYTE, 16> random{};
        if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()),
                BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
            fail(error, "cannot generate a unique staged driver journal name");
            return INVALID_HANDLE_VALUE;
        }
        staged = (std::filesystem::path(destination).parent_path() / L".chast-stage-").wstring();
        for (const BYTE byte : random) {
            staged.push_back(hex[byte >> 4]); staged.push_back(hex[byte & 15]);
        }
        HANDLE file = CreateFileW(staged.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL |
            WRITE_DAC | WRITE_OWNER, FILE_SHARE_READ, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const DWORD code = GetLastError();
            if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) continue;
            fail(error, "cannot create a staged driver journal in the protected state directory");
            return INVALID_HANDLE_VALUE;
        }
        if (!path_matches(file, staged, error) || !harden_machine_state_file_handle(file, staged, error)) {
            CloseHandle(file); DeleteFileW(staged.c_str());
            return INVALID_HANDLE_VALUE;
        }
        return file;
    }
    fail(error, "cannot allocate a unique staged driver journal name");
    return INVALID_HANDLE_VALUE;
}

void discard_staged_store_file(HANDLE file, const std::wstring& staged) {
    if (file && file != INVALID_HANDLE_VALUE) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    } else if (!staged.empty()) DeleteFileW(staged.c_str());
}

bool publish_staged_store_file(HANDLE file, const std::wstring& staged,
    const std::wstring& destination, std::string* error) {
    if (!path_matches(file, staged, error) || !FlushFileBuffers(file))
        return fail(error, "cannot verify and flush the staged driver journal before publication");
    std::vector<BYTE> storage(sizeof(FILE_RENAME_INFO) + (destination.size() + 1) * sizeof(wchar_t));
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    rename->ReplaceIfExists = FALSE; rename->RootDirectory = nullptr;
    rename->FileNameLength = static_cast<DWORD>(destination.size() * sizeof(wchar_t));
    std::copy(destination.c_str(), destination.c_str() + destination.size() + 1, rename->FileName);
    return (SetFileInformationByHandle(file, FileRenameInfo, rename, static_cast<DWORD>(storage.size())) &&
        path_matches(file, destination, error)) ||
        fail(error, "cannot atomically publish the staged driver journal without replacing pending state");
}

bool current_user_sid(std::string& sid) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    std::vector<BYTE> buffer(needed);
    const bool read = needed && GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed);
    CloseHandle(token);
    if (!read) return false;
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &text)) return false;
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) { LocalFree(text); return false; }
    std::string value(static_cast<size_t>(bytes), '\0');
    const bool converted = WideCharToMultiByte(CP_UTF8, 0, text, -1, value.data(), bytes, nullptr, nullptr) != 0;
    LocalFree(text);
    if (!converted) return false;
    value.pop_back();
    sid = std::move(value);
    return true;
}

bool make_acknowledgment(DisplayDriverRecoveryAcknowledgment& acknowledgment, std::string* error) {
    unsigned char bytes[16]{};
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0 ||
        !current_user_sid(acknowledgment.actor_sid))
        return fail(error, "cannot identify the administrator for the recovery audit");
    static constexpr char hex[] = "0123456789abcdef";
    acknowledgment.decision_id.clear();
    acknowledgment.decision_id.reserve(sizeof(bytes) * 2);
    for (const auto byte : bytes) {
        acknowledgment.decision_id.push_back(hex[byte >> 4]);
        acknowledgment.decision_id.push_back(hex[byte & 0x0f]);
    }
    acknowledgment.acknowledged_at = virtual_display_timestamp_utc();
    return true;
}
} // namespace driver_store_detail

bool load_display_driver_store(HANDLE file, DisplayDriverEffectJournal& journal, std::string* error) {
    driver_store_detail::Frame frame;
    uint64_t count = 0;
    if (!driver_store_detail::read(file, frame, count, error)) return false;
    journal = frame.journal;
    return true;
}

bool load_display_driver_store_install(HANDLE file, DisplayDriverInstallMetadata& install,
    bool* present, std::string* error) {
    driver_store_detail::Frame frame;
    uint64_t count = 0;
    if (!driver_store_detail::read(file, frame, count, error)) return false;
    return driver_store_detail::unpack_install(frame.install, install, present) ||
        driver_store_detail::fail(error, "driver install ownership metadata is invalid");
}

bool load_display_driver_store_acknowledgment(HANDLE file,
    DisplayDriverRecoveryAcknowledgment& acknowledgment, bool* present, std::string* error) {
    driver_store_detail::Frame frame;
    uint64_t count = 0;
    if (!driver_store_detail::read(file, frame, count, error)) return false;
    return driver_store_detail::unpack_acknowledgment(frame.acknowledgment, frame.journal,
        acknowledgment, present) ||
        driver_store_detail::fail(error, "driver recovery acknowledgment is invalid");
}

bool append_display_driver_store(HANDLE file, const DisplayDriverEffectJournal& journal, std::string* error) {
    using namespace driver_store_detail;
    Frame last{};
    uint64_t count = 0;
    UINT format = kMagic;
    if (!read(file, last, count, error, true, &format) || count >= 4 || !valid(journal) ||
        (count ? !follows(last.journal, journal) : journal.execution != 0 || journal.outcome != 0))
        return fail(error, "cannot append driver journal transition");
    if (count && !validate_lifecycle_binding(last, error)) return false;
    Frame frame{};
    frame.sequence = count + 1;
    frame.journal = journal;
    if (count) {
        frame.install = last.install;
        std::memcpy(frame.lifecycle_operation_id, last.lifecycle_operation_id,
            sizeof(frame.lifecycle_operation_id));
    }
    frame.checksum = hash(frame);
    // read left the shared file pointer at EOF. Only the parent writes before
    // done/death; only the helper writes after that handoff.
    return append_frame(file, format, frame, error);
}

bool append_display_driver_store_acknowledgment(HANDLE file, const VirtualDisplayProbe& observed,
    const DisplayDriverRecoveryAcknowledgment& acknowledgment, std::string* error) {
    using namespace driver_store_detail;
    Frame last{};
    uint64_t count = 0;
    UINT format = 0;
    VirtualDisplayProbe before;
    if (!read(file, last, count, error, false, &format)) return false;
    if (format != kMagic && format != kMagicV3)
        return fail(error, "administrator acknowledgment requires a CDP3-or-newer journal; legacy evidence remains pending");
    if (count >= 4 || last.acknowledgment.kind ||
        last.journal.action != DisplayDriverAction::Install || last.journal.execution != 1 ||
        last.journal.outcome != 0 || !unpack_display_inventory(last.journal.before, before) ||
        before.adapter_present || before.service_registered ||
        !same_virtual_display_inventory(before, observed))
        return fail(error, "unknown install is not eligible for a no-change acknowledgment");

    Frame frame{};
    frame.sequence = count + 1;
    frame.journal = last.journal;
    std::memcpy(frame.lifecycle_operation_id, last.lifecycle_operation_id,
        sizeof(frame.lifecycle_operation_id));
    if (!pack_display_inventory(observed, frame.journal.after) ||
        !pack_acknowledgment(acknowledgment, frame.journal, frame.acknowledgment,
            kAckUnchangedInstall))
        return fail(error, "cannot encode the administrator recovery acknowledgment");
    frame.install = last.install;
    frame.checksum = hash(frame);
    return append_frame(file, format, frame, error);
}

bool append_unknown_uninstall_acknowledgment(HANDLE file, const VirtualDisplayProbe& observed,
    const DisplayDriverRecoveryAcknowledgment& acknowledgment, std::string* error) {
    using namespace driver_store_detail;
    Frame last{};
    uint64_t count = 0;
    UINT format = 0;
    if (!read(file, last, count, error, false, &format)) return false;
    if (format != kMagic)
        return fail(error, "unknown uninstall acknowledgment requires a CDP4 lifecycle-bound journal; older evidence remains pending");
    if (!validate_lifecycle_binding(last, error)) return false;
    DisplayDriverInstallMetadata install;
    bool has_install = false;
    if (!unpack_install(last.install, install, &has_install) || has_install || count >= 4 ||
        last.acknowledgment.kind ||
        (last.journal.execution != 1 && last.journal.execution != 3) || last.journal.outcome != 0 ||
        (last.journal.action != DisplayDriverAction::Stop &&
         last.journal.action != DisplayDriverAction::Remove))
        return fail(error, "driver journal is not eligible for an unknown uninstall acknowledgment");

    Frame frame{};
    frame.sequence = count + 1;
    frame.journal = last.journal;
    std::memcpy(frame.lifecycle_operation_id, last.lifecycle_operation_id,
        sizeof(frame.lifecycle_operation_id));
    if (!pack_display_inventory(observed, frame.journal.after) ||
        !pack_acknowledgment(acknowledgment, frame.journal, frame.acknowledgment,
            kAckUnknownUninstall))
        return fail(error, "stable uninstall observation is inconsistent with the captured driver identities");
    frame.install = last.install;
    frame.checksum = hash(frame);
    return append_frame(file, format, frame, error);
}

HANDLE create_display_driver_store(const std::wstring& path, const DisplayDriverEffectJournal& journal,
    std::string* error, const DisplayDriverInstallMetadata* install, HANDLE lifecycle_store,
    const std::string& lifecycle_operation_id) {
    using namespace driver_store_detail;
    if (path != display_driver_pending_path()) {
        fail(error, "driver journal path is fixed to the protected machine-state location");
        return INVALID_HANDLE_VALUE;
    }
    const auto directory = std::filesystem::path(path).parent_path().wstring();
    InstallFields fields{};
    if (!valid(journal) || journal.execution || journal.outcome ||
        (install && journal.action != DisplayDriverAction::Install) || !pack_install(install, fields) ||
        !machine_state_directory_trusted(directory, error)) return INVALID_HANDLE_VALUE;
    DriverStoreGate gate;
    if (!gate.acquire(directory, error)) return INVALID_HANDLE_VALUE;
    if (!display_driver_compensation_disk_idle(error)) return INVALID_HANDLE_VALUE;
    const auto lifecycle_path = display_driver_lifecycle_pending_path();
    const DWORD lifecycle_attributes = GetFileAttributesW(lifecycle_path.c_str());
    const bool lifecycle_exists = lifecycle_attributes != INVALID_FILE_ATTRIBUTES;
    if (!lifecycle_exists) {
        const DWORD code = GetLastError();
        if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND) {
            fail(error, "cannot inspect the durable uninstall lifecycle journal");
            return INVALID_HANDLE_VALUE;
        }
    }
    if (lifecycle_exists != (lifecycle_store != nullptr) ||
        (lifecycle_exists && !validate_display_driver_lifecycle_capability(
            lifecycle_store, lifecycle_operation_id, journal.action, error))) {
        fail(error, "another uninstall lifecycle owns the durable driver transaction gate");
        return INVALID_HANDLE_VALUE;
    }
    const bool uninstall_action = journal.action == DisplayDriverAction::Stop ||
        journal.action == DisplayDriverAction::Remove;
    if (uninstall_action != lifecycle_exists ||
        (lifecycle_exists && !valid_hex(lifecycle_operation_id, 32)) ||
        (!lifecycle_exists && !lifecycle_operation_id.empty())) {
        fail(error, "driver command lifecycle identity is missing, unexpected or invalid");
        return INVALID_HANDLE_VALUE;
    }
    if (uninstall_action) {
        DisplayDriverLifecycleState lifecycle;
        VirtualDisplayProbe command_baseline;
        if (!load_display_driver_lifecycle_store(lifecycle_store, lifecycle, error) ||
            !unpack_display_inventory(journal.before, command_baseline) ||
            !same_virtual_display_inventory(command_baseline, journal.action == DisplayDriverAction::Stop
                ? lifecycle.baseline : lifecycle.observed)) {
            fail(error, "driver command baseline changed after its lifecycle snapshot");
            return INVALID_HANDLE_VALUE;
        }
    }
    std::wstring staged;
    HANDLE file = create_staged_store_file(path, staged, error);
    if (file == INVALID_HANDLE_VALUE) {
        return file;
    }
    Frame initial{};
    initial.sequence = 1;
    initial.journal = journal;
    initial.install = fields;
    if (!lifecycle_operation_id.empty() &&
        !copy_text(initial.lifecycle_operation_id, sizeof(initial.lifecycle_operation_id), lifecycle_operation_id)) {
        discard_staged_store_file(file, staged);
        CloseHandle(file);
        return INVALID_HANDLE_VALUE;
    }
    initial.checksum = hash(initial);
    DWORD bytes = 0;
    if (!WriteFile(file, &initial, sizeof(initial), &bytes, nullptr) || bytes != sizeof(initial) ||
        !FlushFileBuffers(file) || !publish_staged_store_file(file, staged, path, error)) {
        discard_staged_store_file(file, staged);
        CloseHandle(file);
        return INVALID_HANDLE_VALUE; // The final pending name is published only after a complete durable frame.
    }
    return file;
}

bool commit_display_driver_store_install(HANDLE file, std::string* error,
    const std::function<bool(const DisplayDriverInstallMetadata&, std::string*)>& commit) {
    using namespace driver_store_detail;
    Frame frame{};
    uint64_t count = 0;
    if (!read(file, frame, count, error)) return false;
    if (frame.acknowledgment.kind) return true; // No-change acknowledgment never claims ownership.
    DisplayDriverInstallMetadata metadata;
    bool present = false;
    if (!unpack_install(frame.install, metadata, &present))
        return fail(error, "driver install ownership metadata is invalid");
    if (!present) return true;
    if (frame.journal.action != DisplayDriverAction::Install)
        return fail(error, "install ownership metadata is attached to a non-install transaction");
    if (frame.journal.outcome == 1) return true; // Proven not run: keep the captured prior record.
    if (frame.journal.outcome != 2)
        return fail(error, "install ownership cannot be committed before a confirmed install effect");
    if (commit) return commit(metadata, error);
    return commit_virtual_display_install_transaction(metadata.previous_present,
        metadata.previous_record_json, metadata.resulting_record_json, error);
}

bool retire_display_driver_store(HANDLE file, std::string* error) {
    using namespace driver_store_detail;
    DisplayDriverEffectJournal journal;
    DisplayDriverRecoveryAcknowledgment acknowledgment;
    bool has_acknowledgment = false;
    if (!load_display_driver_store(file, journal, error) ||
        !load_display_driver_store_acknowledgment(file, acknowledgment, &has_acknowledgment, error) ||
        (!journal.outcome && !has_acknowledgment))
        return fail(error, "cannot retire a driver journal without a terminal result");
    const auto path = path_of(file);
    const auto directory = std::filesystem::path(path).parent_path().wstring();
    if (path.empty() || !machine_state_directory_trusted(directory, error)) return false;
    const auto destination = path + L".last";
    if (!machine_state_file_trusted(destination, error)) return false;
    std::vector<BYTE> buffer(sizeof(FILE_RENAME_INFO) + (destination.size() + 1) * sizeof(wchar_t));
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
    rename->ReplaceIfExists = TRUE;
    rename->FileNameLength = static_cast<DWORD>(destination.size() * sizeof(wchar_t));
    std::copy(destination.c_str(), destination.c_str() + destination.size() + 1, rename->FileName);
    return (FlushFileBuffers(file) && SetFileInformationByHandle(file, FileRenameInfo, rename,
        static_cast<DWORD>(buffer.size()))) ||
        fail(error, "cannot retain the completed driver result; pending record remains");
}

bool recover_display_driver_store(const std::wstring& path, std::string* error,
    const std::function<VirtualDisplayProbe()>& read,
    const std::function<bool(const std::vector<std::wstring>&, std::string*)>& stopped,
    const std::function<bool(const DisplayDriverInstallMetadata&, std::string*)>& commit) {
    using namespace driver_store_detail;
    if (path != display_driver_pending_path())
        return fail(error, "driver recovery path is fixed to the protected machine-state location");
    const auto directory = std::filesystem::path(path).parent_path().wstring();
    if (!machine_state_directory_trusted(directory, error)) return false;
    DriverStoreGate gate;
    if (!gate.acquire(directory, error)) return false;
    if (!display_driver_compensation_disk_idle(error)) return false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return fail(error, "driver journal is absent, inaccessible or still held by its recovery process");
    struct Close { HANDLE file; ~Close() { CloseHandle(file); } } close{file};
    DisplayDriverEffectJournal journal;
    if (!load_display_driver_store(file, journal, error)) return false;
    Frame binding{};
    uint64_t binding_count = 0;
    if (!driver_store_detail::read(file, binding, binding_count, error) ||
        !validate_lifecycle_binding(binding, error)) return false;
    DisplayDriverRecoveryAcknowledgment acknowledgment;
    bool has_acknowledgment = false;
    if (!load_display_driver_store_acknowledgment(file, acknowledgment, &has_acknowledgment, error)) return false;
    if (has_acknowledgment) return retire_display_driver_store(file, error);
    if (journal.execution == 1)
        return fail(error, "driver execution is unknown; cannot replay or discard its durable intent");
    if (!journal.outcome) {
        if (!journal.execution) journal.execution = 2; // Intent was durably written before every possible launch.
        if (!display_driver_effect_ready(journal, error, read, stopped) ||
            !append_display_driver_store(file, journal, error)) return false;
    }
    return commit_display_driver_store_install(file, error, commit) && retire_display_driver_store(file, error);
}

bool acknowledge_unchanged_unknown_display_driver_store(const std::wstring& path,
    std::string* error, const std::function<VirtualDisplayProbe()>& read,
    DisplayDriverRecoveryAcknowledgment* acknowledgment) {
    using namespace driver_store_detail;
    if (path != display_driver_pending_path())
        return fail(error, "driver recovery path is fixed to the protected machine-state location");
    const auto directory = std::filesystem::path(path).parent_path().wstring();
    if (!machine_state_directory_trusted(directory, error)) return false;
    DriverStoreGate gate;
    if (!gate.acquire(directory, error)) return false;
    if (!display_driver_compensation_disk_idle(error)) return false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return fail(error, "driver journal is absent, inaccessible or still held by its recovery process");
    struct Close { HANDLE file; ~Close() { CloseHandle(file); } } close{file};

    Frame frame{};
    uint64_t count = 0;
    UINT format = 0;
    if (!driver_store_detail::read(file, frame, count, error, false, &format)) return false;
    const auto journal = frame.journal;
    DisplayDriverRecoveryAcknowledgment saved;
    bool has_saved = false;
    if (!unpack_acknowledgment(frame.acknowledgment, journal, saved, &has_saved))
        return fail(error, "driver recovery acknowledgment is invalid");
    if (has_saved) {
        if (saved.kind != kAckUnchangedInstall)
            return fail(error, "pending journal contains a different administrator recovery decision");
        if (acknowledgment) *acknowledgment = saved;
        const bool retired = retire_display_driver_store(file, error);
        if (retired && error) error->clear();
        return retired;
    }
    if (journal.action != DisplayDriverAction::Install || journal.execution != 1 || journal.outcome != 0)
        return fail(error, "only an unknown install transaction can be acknowledged as unchanged");
    if (format != kMagic && format != kMagicV3)
        return fail(error, "administrator acknowledgment requires a CDP3 journal; legacy evidence remains pending");
    if (!validate_lifecycle_binding(frame, error)) return false;

    VirtualDisplayProbe before;
    if (!unpack_display_inventory(journal.before, before) || before.adapter_present || before.service_registered)
        return fail(error, "the original install baseline was not an empty driver inventory");
    const auto observe = [&] { return read ? read() : probe_virtual_display(); };
    const auto first = observe();
    const auto second = observe();
    if (!same_virtual_display_inventory(before, first) || !same_virtual_display_inventory(first, second))
        return fail(error, "current devices do not match a stable pre-install inventory; transaction remains pending");

    DisplayDriverRecoveryAcknowledgment decision;
    if (!make_acknowledgment(decision, error)) return false;
    decision.kind = kAckUnchangedInstall;
    if (
        !append_display_driver_store_acknowledgment(file, second, decision, error) ||
        !commit_display_driver_store_install(file, error) || !retire_display_driver_store(file, error)) return false;
    if (acknowledgment) *acknowledgment = std::move(decision);
    if (error) error->clear();
    return true;
}

bool acknowledge_unknown_uninstall_driver_store(const std::wstring& path,
    std::string* error, const std::function<VirtualDisplayProbe()>& read,
    DisplayDriverRecoveryAcknowledgment* acknowledgment) {
    using namespace driver_store_detail;
    if (path != display_driver_pending_path())
        return fail(error, "driver recovery path is fixed to the protected machine-state location");
    const auto directory = std::filesystem::path(path).parent_path().wstring();
    if (!machine_state_directory_trusted(directory, error)) return false;
    DriverStoreGate gate;
    if (!gate.acquire(directory, error)) return false;
    if (!display_driver_compensation_disk_idle(error)) return false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return fail(error, "driver journal is absent, inaccessible or still held by its helper");
    struct Close { HANDLE file; ~Close() { CloseHandle(file); } } close{file};

    Frame frame{};
    uint64_t count = 0;
    UINT format = 0;
    if (!driver_store_detail::read(file, frame, count, error, false, &format)) return false;
    if (!validate_lifecycle_binding(frame, error)) return false;
    const auto action = frame.journal.action;
    DisplayDriverRecoveryAcknowledgment saved;
    bool has_saved = false;
    if (!unpack_acknowledgment(frame.acknowledgment, frame.journal, saved, &has_saved))
        return fail(error, "driver recovery acknowledgment is invalid");
    if (has_saved) {
        if (saved.kind != kAckUnknownUninstall)
            return fail(error, "pending journal contains a different administrator recovery decision");
        if (acknowledgment) *acknowledgment = saved;
        const bool retired = retire_display_driver_store(file, error);
        if (retired && error) error->clear();
        return retired;
    }
    if (format != kMagic)
        return fail(error, "unknown uninstall acknowledgment requires a CDP3 journal; legacy evidence remains pending");
    if (count >= 4 || (action != DisplayDriverAction::Stop && action != DisplayDriverAction::Remove) ||
        (frame.journal.execution != 1 && frame.journal.execution != 3) || frame.journal.outcome != 0)
        return fail(error, "only an unknown stop/remove execution can receive an uninstall acknowledgment");

    DisplayDriverInstallMetadata install;
    bool has_install = false;
    if (!unpack_install(frame.install, install, &has_install) || has_install)
        return fail(error, "unknown uninstall journal contains unexpected install ownership metadata");
    VirtualDisplayProbe command_baseline;
    if (!unpack_display_inventory(frame.journal.before, command_baseline))
        return fail(error, "unknown uninstall journal has an invalid captured command inventory");

    const auto lifecycle_path = display_driver_lifecycle_pending_path();
    HANDLE lifecycle_probe = CreateFileW(lifecycle_path.c_str(), GENERIC_READ | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (lifecycle_probe == INVALID_HANDLE_VALUE)
        return fail(error, "a matching uninstall lifecycle journal is required for this decision");
    DisplayDriverLifecycleState lifecycle_state;
    const bool lifecycle_loaded = load_display_driver_lifecycle_store(lifecycle_probe, lifecycle_state, error);
    CloseHandle(lifecycle_probe);
    if (!lifecycle_loaded) return false;
    HANDLE lifecycle = open_display_driver_lifecycle_store(lifecycle_path,
        lifecycle_state.operation_id, error);
    if (lifecycle == INVALID_HANDLE_VALUE) return false;
    struct LifecycleClose { HANDLE file; ~LifecycleClose() { CloseHandle(file); } } lifecycle_close{lifecycle};
    if (!load_display_driver_lifecycle_store(lifecycle, lifecycle_state, error) ||
        !validate_display_driver_lifecycle_capability(lifecycle, lifecycle_state.operation_id, action, error))
        return false;
    if (action == DisplayDriverAction::Stop) {
        if (!same_virtual_display_inventory(command_baseline, lifecycle_state.baseline))
            return fail(error, "unknown stop command does not match the lifecycle's original baseline");
    } else if (!same_virtual_display_inventory(command_baseline, lifecycle_state.observed)) {
        return fail(error, "unknown remove command does not match the lifecycle's confirmed stopped inventory");
    }

    const auto observe = [&] { return read ? read() : probe_virtual_display(); };
    const auto first = observe();
    const auto second = observe();
    if (!same_virtual_display_inventory(first, second))
        return fail(error, "uninstall acknowledgment scans were incomplete or disagreed; command remains pending");
    DisplayDriverRecoveryAcknowledgment decision;
    if (!make_acknowledgment(decision, error)) return false;
    decision.kind = kAckUnknownUninstall;
    if (!append_unknown_uninstall_acknowledgment(file, second, decision, error) ||
        !retire_display_driver_store(file, error)) return false;
    if (acknowledgment) *acknowledgment = std::move(decision);
    if (error) error->clear();
    return true;
}
} // namespace chast
