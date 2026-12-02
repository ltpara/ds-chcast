#include "win/display_driver_lifecycle_store.h"
#include "win/display_driver_compensation_store.h"
#include "chast/machine_state_security.h"
#include "chast/virtual_display.h"
#include "win/display_topology_store.h"
#include <bcrypt.h>
#include <cfgmgr32.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>
#include <sddl.h>
#include <vector>

namespace chast {
namespace {
constexpr UINT kMagicV1 = 0x43444c31; // CDL1: observation and audit only.
constexpr UINT kMagicV2 = 0x43444c32; // CDL2: runtime and installation ownership.
constexpr UINT kMagic = 0x43444c33; // CDL3: original desktop bound to the same operation.
constexpr size_t kSidBytes = 256;
struct AuditFields {
    UINT present = 0;
    char decision_id[33]{};
    char actor_sid[kSidBytes]{};
    char acknowledged_at[32]{};
};
struct FrameV1 {
    UINT magic = kMagicV1;
    UINT bytes = sizeof(FrameV1);
    uint64_t sequence = 0;
    char operation_id[33]{};
    DisplayDriverLifecyclePhase phase = DisplayDriverLifecyclePhase::StopIntent;
    PackedDisplayInventory baseline{}, observed{};
    AuditFields audit{};
    uint64_t checksum = 0;
};
struct RestoreFields {
    UINT present = 0, adapters = 0;
    struct Runtime { UINT status = 0, problem = 0; } runtime[16]{};
    char package_sha256[65]{};
    char ownership_json[8192]{};
    BYTE reserved[3]{};
};
struct FrameV2 {
    UINT magic = kMagicV2, bytes = sizeof(FrameV2);
    uint64_t sequence = 0;
    char operation_id[33]{};
    DisplayDriverLifecyclePhase phase = DisplayDriverLifecyclePhase::StopIntent;
    PackedDisplayInventory baseline{}, observed{};
    AuditFields audit{};
    RestoreFields restore{};
    uint64_t checksum = 0;
};
struct Frame {
    UINT magic = kMagic, bytes = sizeof(Frame);
    uint64_t sequence = 0;
    char operation_id[33]{};
    DisplayDriverLifecyclePhase phase = DisplayDriverLifecyclePhase::StopIntent;
    PackedDisplayInventory baseline{}, observed{};
    AuditFields audit{};
    RestoreFields restore{};
    UINT topology_bytes = 0;
    BYTE topology[65536]{};
    uint64_t checksum = 0;
};
struct LifecycleHandle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~LifecycleHandle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

bool fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}
class LifecycleTransactionGate {
public:
    ~LifecycleTransactionGate() { if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_); }
    bool acquire(const std::wstring& directory, std::string* error, bool read_only = false) {
        if (!machine_state_directory_trusted(directory, error)) return false;
        const auto path = (std::filesystem::path(directory) / L"display-driver.transaction-gate").wstring();
        for (unsigned attempt = 0; attempt != 200; ++attempt) {
            const DWORD access = read_only ? GENERIC_READ | READ_CONTROL
                : GENERIC_READ | GENERIC_WRITE | READ_CONTROL | WRITE_DAC | WRITE_OWNER;
            file_ = CreateFileW(path.c_str(), access,
                0, nullptr, read_only ? OPEN_EXISTING : OPEN_ALWAYS,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH,
                nullptr);
            if (file_ != INVALID_HANDLE_VALUE) {
                const DWORD result = GetLastError();
                BY_HANDLE_FILE_INFORMATION info{};
                const bool valid = GetFileType(file_) == FILE_TYPE_DISK && GetFileInformationByHandle(file_, &info) &&
                    !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
                    info.nNumberOfLinks == 1 && (read_only || result == ERROR_ALREADY_EXISTS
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
bool copy(char* out, size_t capacity, const std::string& value) {
    if (value.size() >= capacity) return false;
    std::memcpy(out, value.data(), value.size());
    out[value.size()] = '\0';
    return true;
}
bool hex_id(const std::string& value) {
    return value.size() == 32 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
template<class T> uint64_t checksum(const T& frame) {
    uint64_t value = 14695981039346656037ull;
    const auto* bytes = reinterpret_cast<const unsigned char*>(&frame);
    for (size_t i = 0; i < offsetof(T, checksum); ++i) {
        value ^= bytes[i];
        value *= 1099511628211ull;
    }
    return value;
}
bool valid_digest(const std::string& value) {
    return value.size() == 64 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
bool runtime_matches(const VirtualDisplayProbe& inventory,
    const std::vector<VirtualDisplayAdapterRuntime>& adapters) {
    if (adapters.size() != inventory.adapter_instances.size() || adapters.empty() || adapters.size() > 16)
        return false;
    for (size_t i = 0; i < adapters.size(); ++i) {
        if (adapters[i].instance != inventory.adapter_instances[i] ||
            (!(adapters[i].status & DN_HAS_PROBLEM) && adapters[i].problem)) return false;
    }
    return true;
}
bool restore_baseline_valid(const VirtualDisplayProbe& inventory, const DisplayDriverRestoreBaseline& baseline) {
    VirtualDisplayInstallRecord record;
    return same_virtual_display_inventory(inventory, inventory) && inventory.adapter_present &&
        inventory.service_registered && runtime_matches(inventory, baseline.adapters) &&
        valid_digest(baseline.package_sha256) && !baseline.ownership_json.empty() &&
        baseline.ownership_json.size() < sizeof(RestoreFields::ownership_json) &&
        parse_virtual_display_install_json(baseline.ownership_json, &record, nullptr) &&
        record.provider == "usbmmidd" && record.owned && hex_id(record.transaction_id) &&
        record.package_sha256 == baseline.package_sha256 &&
        virtual_display_install_json(record) == baseline.ownership_json;
}
bool pack_restore(const VirtualDisplayProbe& inventory, const DisplayDriverRestoreBaseline& baseline,
    RestoreFields& fields) {
    fields = {};
    if (!restore_baseline_valid(inventory, baseline)) return false;
    fields.present = 1;
    fields.adapters = static_cast<UINT>(baseline.adapters.size());
    for (size_t i = 0; i < baseline.adapters.size(); ++i)
        fields.runtime[i] = {baseline.adapters[i].status, baseline.adapters[i].problem};
    return copy(fields.package_sha256, sizeof(fields.package_sha256), baseline.package_sha256) &&
        copy(fields.ownership_json, sizeof(fields.ownership_json), baseline.ownership_json);
}
bool unpack_restore(const VirtualDisplayProbe& inventory, const RestoreFields& fields,
    DisplayDriverRestoreBaseline& baseline, bool& present) {
    baseline = {}; present = false;
    if (!fields.present) {
        const RestoreFields empty{};
        return std::memcmp(&fields, &empty, sizeof(fields)) == 0;
    }
    if (fields.present != 1 || fields.adapters != inventory.adapter_instances.size() ||
        fields.adapters > 16 || !std::memchr(fields.package_sha256, 0, sizeof(fields.package_sha256)) ||
        !std::memchr(fields.ownership_json, 0, sizeof(fields.ownership_json))) return false;
    baseline.package_sha256 = fields.package_sha256;
    baseline.ownership_json = fields.ownership_json;
    for (size_t i = 0; i < fields.adapters; ++i)
        baseline.adapters.push_back({inventory.adapter_instances[i], fields.runtime[i].status, fields.runtime[i].problem});
    RestoreFields canonical{};
    if (!pack_restore(inventory, baseline, canonical) || std::memcmp(&canonical, &fields, sizeof(fields))) return false;
    present = true;
    return true;
}
bool inventory_valid(const PackedDisplayInventory& packed, VirtualDisplayProbe& probe) {
    return unpack_display_inventory(packed, probe) && probe.scan_error.empty();
}
bool same_driver_identity(const VirtualDisplayProbe& left, const VirtualDisplayProbe& right) {
    return left.adapter_instances == right.adapter_instances &&
        left.service_registered == right.service_registered;
}
bool abandoned_inventory_valid(const VirtualDisplayProbe& baseline, const VirtualDisplayProbe& observed) {
    const auto subset = [](const auto& current, const auto& original) {
        return std::includes(original.begin(), original.end(), current.begin(), current.end());
    };
    return subset(observed.adapter_instances, baseline.adapter_instances) &&
        subset(observed.monitor_instances, baseline.monitor_instances) &&
        (!observed.service_registered || baseline.service_registered);
}
std::wstring path_of(HANDLE file) {
    constexpr DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
    const DWORD required = GetFinalPathNameByHandleW(file, nullptr, 0, flags);
    if (!required) return {};
    std::vector<wchar_t> path(static_cast<size_t>(required) + 1);
    const DWORD size = GetFinalPathNameByHandleW(file, path.data(), static_cast<DWORD>(path.size()), flags);
    return size && size < path.size() ? std::wstring(path.data(), size) : std::wstring();
}
bool file_and_parent_trusted(HANDLE file, std::string* error) {
    const auto path = path_of(file);
    return !path.empty() &&
        machine_state_directory_trusted(std::filesystem::path(path).parent_path().wstring(), error) &&
        machine_state_file_handle_trusted(file, error);
}
bool removed_inventory(const VirtualDisplayProbe& probe) {
    return !probe.adapter_present && !probe.service_registered && !probe.active_monitors &&
        probe.adapter_instances.empty() && probe.monitor_instances.empty();
}
bool stopped_inventory(const VirtualDisplayProbe& baseline, const VirtualDisplayProbe& observed) {
    return same_driver_identity(baseline, observed) && observed.active_monitors == 0;
}
bool valid_timestamp(const std::string& time) {
    if (time.size() != 20 || time[4] != '-' || time[7] != '-' || time[10] != 'T' ||
        time[13] != ':' || time[16] != ':' || time[19] != 'Z') return false;
    for (size_t i = 0; i < time.size(); ++i) {
        if (i == 4 || i == 7 || i == 10 || i == 13 || i == 16 || i == 19) continue;
        if (time[i] < '0' || time[i] > '9') return false;
    }
    return true;
}
bool audit_empty(const AuditFields& audit) {
    return audit.present == 0 &&
        std::all_of(std::begin(audit.decision_id), std::end(audit.decision_id), [](char c) { return c == '\0'; }) &&
        std::all_of(std::begin(audit.actor_sid), std::end(audit.actor_sid), [](char c) { return c == '\0'; }) &&
        std::all_of(std::begin(audit.acknowledged_at), std::end(audit.acknowledged_at), [](char c) { return c == '\0'; });
}
bool audit_valid(const AuditFields& audit, DisplayDriverLifecyclePhase phase) {
    if (phase != DisplayDriverLifecyclePhase::Abandoned) return audit_empty(audit);
    if (audit.present != 1 ||
        !std::memchr(audit.decision_id, 0, sizeof(audit.decision_id)) ||
        !std::memchr(audit.actor_sid, 0, sizeof(audit.actor_sid)) ||
        !std::memchr(audit.acknowledged_at, 0, sizeof(audit.acknowledged_at))) return false;
    const std::string id = audit.decision_id, sid = audit.actor_sid, time = audit.acknowledged_at;
    return hex_id(id) && sid.starts_with("S-") && !sid.empty() && valid_timestamp(time);
}
bool pack_audit(const DisplayDriverLifecycleAcknowledgment& source, AuditFields& audit) {
    audit.present = 1;
    return copy(audit.decision_id, sizeof(audit.decision_id), source.decision_id) &&
        copy(audit.actor_sid, sizeof(audit.actor_sid), source.actor_sid) &&
        copy(audit.acknowledged_at, sizeof(audit.acknowledged_at), source.acknowledged_at);
}
bool unpack_audit(const AuditFields& source, DisplayDriverLifecycleAcknowledgment& out, bool* present) {
    if (!source.present) {
        if (!audit_empty(source)) return false;
        out = {};
        if (present) *present = false;
        return true;
    }
    out.decision_id = source.decision_id;
    out.actor_sid = source.actor_sid;
    out.acknowledged_at = source.acknowledged_at;
    if (present) *present = true;
    return true;
}
bool read_all(HANDLE file, Frame& last, uint64_t& count, std::string* error) {
    if (!file_and_parent_trusted(file, error)) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{}, start{};
    UINT header[2]{}; DWORD header_bytes = 0;
    if (!GetFileInformationByHandle(file, &info) || GetFileType(file) != FILE_TYPE_DISK ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        info.nNumberOfLinks != 1 || !GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
        size.QuadPart > static_cast<LONGLONG>(4 * sizeof(Frame)) ||
        !SetFilePointerEx(file, start, nullptr, FILE_BEGIN) ||
        !ReadFile(file, header, sizeof(header), &header_bytes, nullptr) || header_bytes != sizeof(header))
        return fail(error, "uninstall lifecycle journal is not a complete protected regular file");
    const bool legacy = header[0] == kMagicV1 && header[1] == sizeof(FrameV1);
    const bool v2 = header[0] == kMagicV2 && header[1] == sizeof(FrameV2);
    if ((!legacy && !v2 && (header[0] != kMagic || header[1] != sizeof(Frame))) ||
        size.QuadPart % header[1] || size.QuadPart / header[1] > 4 ||
        !SetFilePointerEx(file, start, nullptr, FILE_BEGIN))
        return fail(error, "uninstall lifecycle version or frame size is invalid");
    count = static_cast<uint64_t>(size.QuadPart / header[1]);
    for (uint64_t i = 0; i < count; ++i) {
        auto frame_storage = std::make_unique<Frame>();
        auto& frame = *frame_storage;
        DWORD bytes = 0;
        if (legacy) {
            auto old_storage = std::make_unique<FrameV1>();
            auto& old = *old_storage;
            if (!ReadFile(file, &old, sizeof(old), &bytes, nullptr) || bytes != sizeof(old) ||
                old.magic != kMagicV1 || old.bytes != sizeof(old) || old.checksum != checksum(old))
                return fail(error, "legacy uninstall lifecycle frame is invalid or damaged");
            frame.magic = old.magic; frame.bytes = old.bytes; frame.sequence = old.sequence;
            std::copy(std::begin(old.operation_id), std::end(old.operation_id), frame.operation_id);
            frame.phase = old.phase; frame.baseline = old.baseline; frame.observed = old.observed; frame.audit = old.audit;
        } else if (v2) {
            auto old_storage = std::make_unique<FrameV2>();
            auto& old = *old_storage;
            if (!ReadFile(file, &old, sizeof(old), &bytes, nullptr) || bytes != sizeof(old) ||
                old.magic != kMagicV2 || old.bytes != sizeof(old) || old.checksum != checksum(old))
                return fail(error, "CDL2 uninstall lifecycle frame is invalid or damaged");
            frame.magic = old.magic; frame.bytes = old.bytes; frame.sequence = old.sequence;
            std::copy(std::begin(old.operation_id), std::end(old.operation_id), frame.operation_id);
            frame.phase = old.phase; frame.baseline = old.baseline; frame.observed = old.observed;
            frame.audit = old.audit; frame.restore = old.restore;
        } else if (!ReadFile(file, &frame, sizeof(frame), &bytes, nullptr) || bytes != sizeof(frame) ||
            frame.magic != kMagic || frame.bytes != sizeof(frame) || frame.checksum != checksum(frame)) {
            return fail(error, "uninstall lifecycle frame is invalid or damaged");
        }
        if (frame.sequence != i + 1 || frame.operation_id[32] != '\0' ||
            !hex_id(std::string(frame.operation_id, 32)) ||
            frame.phase < DisplayDriverLifecyclePhase::StopIntent ||
            frame.phase > DisplayDriverLifecyclePhase::Abandoned || !audit_valid(frame.audit, frame.phase))
            return fail(error, "uninstall lifecycle journal frame is invalid or damaged");
        VirtualDisplayProbe baseline, observed;
        if (!inventory_valid(frame.baseline, baseline) || !baseline.adapter_present ||
            !baseline.service_registered || !inventory_valid(frame.observed, observed))
            return fail(error, "uninstall lifecycle journal inventory is incomplete");
        DisplayDriverRestoreBaseline restore;
        bool has_restore = false;
        if (!unpack_restore(baseline, frame.restore, restore, has_restore))
            return fail(error, "uninstall lifecycle restore baseline is invalid");
        if (frame.topology_bytes > sizeof(frame.topology) ||
            std::any_of(frame.topology + frame.topology_bytes, std::end(frame.topology), [](BYTE b) { return b != 0; }))
            return fail(error, "uninstall lifecycle desktop payload is invalid");
        if (frame.topology_bytes) {
            DisplayUninstallTopology desktop;
            if (!has_restore || !decode_display_uninstall_topology(
                    {frame.topology, frame.topology + frame.topology_bytes}, desktop, error)) return false;
        }
        if (i == 0) {
            if (frame.phase != DisplayDriverLifecyclePhase::StopIntent || frame.audit.present ||
                !same_virtual_display_inventory(baseline, observed))
                return fail(error, "uninstall lifecycle journal has an invalid initial state");
        } else {
            VirtualDisplayProbe old_baseline, old_observed;
            if (std::strcmp(last.operation_id, frame.operation_id) != 0 ||
                std::memcmp(&last.baseline, &frame.baseline, sizeof(frame.baseline)) != 0 ||
                std::memcmp(&last.restore, &frame.restore, sizeof(frame.restore)) != 0 ||
                last.topology_bytes != frame.topology_bytes ||
                std::memcmp(last.topology, frame.topology, sizeof(frame.topology)) != 0 ||
                !inventory_valid(last.baseline, old_baseline) || !inventory_valid(last.observed, old_observed))
                return fail(error, "uninstall lifecycle transaction identity or baseline changed");
            const auto same_observed = std::memcmp(&last.observed, &frame.observed, sizeof(frame.observed)) == 0;
            const bool transition =
                (last.phase == DisplayDriverLifecyclePhase::StopIntent &&
                    (frame.phase == DisplayDriverLifecyclePhase::StopConfirmed || frame.phase == DisplayDriverLifecyclePhase::Abandoned)) ||
                (last.phase == DisplayDriverLifecyclePhase::StopConfirmed &&
                    (frame.phase == DisplayDriverLifecyclePhase::RemoveIntent || frame.phase == DisplayDriverLifecyclePhase::Abandoned)) ||
                (last.phase == DisplayDriverLifecyclePhase::RemoveIntent &&
                    (frame.phase == DisplayDriverLifecyclePhase::RemoveConfirmed || frame.phase == DisplayDriverLifecyclePhase::Abandoned));
            if (!transition ||
                (frame.phase != DisplayDriverLifecyclePhase::Abandoned && frame.audit.present) ||
                (frame.phase == DisplayDriverLifecyclePhase::StopConfirmed &&
                    !stopped_inventory(old_baseline, observed)) ||
                (frame.phase == DisplayDriverLifecyclePhase::RemoveIntent && !same_observed) ||
                (frame.phase == DisplayDriverLifecyclePhase::RemoveConfirmed && !removed_inventory(observed)) ||
                (frame.phase == DisplayDriverLifecyclePhase::Abandoned &&
                    !abandoned_inventory_valid(old_baseline, observed)))
                return fail(error, "uninstall lifecycle journal transition is invalid");
        }
        last = frame;
    }
    return true;
}
bool identity_matches(HANDLE file, const std::wstring& path, std::string* error) {
    auto actual = path_of(file);
    const DWORD required = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (actual.empty() || !required)
        return fail(error, "cannot verify the uninstall lifecycle journal path identity");
    std::vector<wchar_t> full(static_cast<size_t>(required) + 1);
    const DWORD size = GetFullPathNameW(path.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (!size || size >= full.size())
        return fail(error, "cannot verify the uninstall lifecycle journal path identity");
    std::wstring expected(full.data(), size);
    const auto strip_extended = [](std::wstring& value) {
        if (value.starts_with(L"\\\\?\\UNC\\")) value = L"\\\\" + value.substr(8);
        else if (value.starts_with(L"\\\\?\\")) value.erase(0, 4);
    };
    strip_extended(actual); strip_extended(expected);
    if (CompareStringOrdinal(actual.c_str(), -1, expected.c_str(), -1, TRUE) != CSTR_EQUAL)
        return fail(error, "uninstall lifecycle path changed while opening its journal");
    return file_and_parent_trusted(file, error);
}
bool staged_path(const std::wstring& destination, std::wstring& staged, std::string* error) {
    std::array<BYTE, 16> random{};
    if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()),
            BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        return fail(error, "cannot generate a unique temporary journal name");
    static constexpr wchar_t hex[] = L"0123456789abcdef";
    staged = (std::filesystem::path(destination).parent_path() / L".chast-stage-").wstring();
    for (const BYTE byte : random) {
        staged.push_back(hex[byte >> 4]);
        staged.push_back(hex[byte & 15]);
    }
    return true;
}
HANDLE create_staged_machine_state_file(const std::wstring& destination, std::wstring& staged,
    std::string* error) {
    const auto directory = std::filesystem::path(destination).parent_path().wstring();
    if (!machine_state_directory_trusted(directory, error)) return INVALID_HANDLE_VALUE;
    for (unsigned attempt = 0; attempt != 8; ++attempt) {
        if (!staged_path(destination, staged, error)) return INVALID_HANDLE_VALUE;
        HANDLE file = CreateFileW(staged.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL |
            WRITE_DAC | WRITE_OWNER, FILE_SHARE_READ, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const DWORD code = GetLastError();
            if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) continue;
            const std::string detail = "cannot create a unique staged journal in the protected state directory (Windows error " +
                std::to_string(code) + ")";
            fail(error, detail.c_str());
            return INVALID_HANDLE_VALUE;
        }
        if (!identity_matches(file, staged, error) || !harden_machine_state_file_handle(file, staged, error)) {
            CloseHandle(file);
            DeleteFileW(staged.c_str());
            return INVALID_HANDLE_VALUE;
        }
        return file;
    }
    fail(error, "cannot allocate a unique staged journal name");
    return INVALID_HANDLE_VALUE;
}
void discard_staged_machine_state_file(HANDLE file, const std::wstring& staged) {
    if (file && file != INVALID_HANDLE_VALUE) {
        // The handle follows a successful rename. Only mark it for deletion
        // while it still names the temporary stage; otherwise it may now be
        // the sole authoritative recovery journal at its published path.
        if (!identity_matches(file, staged, nullptr)) return;
        FILE_DISPOSITION_INFO disposition{TRUE};
        SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    } else if (!staged.empty()) {
        DeleteFileW(staged.c_str());
    }
}
bool publish_staged_machine_state_file(HANDLE file, const std::wstring& staged,
    const std::wstring& destination, std::string* error) {
    if (!identity_matches(file, staged, error) || !FlushFileBuffers(file))
        return fail(error, "cannot verify and flush the staged journal before publication");
    std::vector<BYTE> storage(sizeof(FILE_RENAME_INFO) + (destination.size() + 1) * sizeof(wchar_t));
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    rename->ReplaceIfExists = FALSE;
    rename->RootDirectory = nullptr;
    rename->FileNameLength = static_cast<DWORD>(destination.size() * sizeof(wchar_t));
    std::copy(destination.c_str(), destination.c_str() + destination.size() + 1, rename->FileName);
    if (!SetFileInformationByHandle(file, FileRenameInfo, rename, static_cast<DWORD>(storage.size())))
        return fail(error, "cannot atomically publish the staged journal without replacing existing recovery state");
    // From this point the handle names the authoritative destination. A failed
    // post-rename identity check must never route callers through staged-file
    // cleanup, which would mark the newly published recovery journal for delete.
    if (!identity_matches(file, destination, error))
        return fail(error, "the recovery journal was renamed into place but its published identity could not be verified; preserve it");
    return true;
}
bool make_ack(DisplayDriverLifecycleAcknowledgment& ack, std::string* error) {
    unsigned char raw[16]{};
    HANDLE token = nullptr;
    if (BCryptGenRandom(nullptr, raw, sizeof(raw), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0 ||
        !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return fail(error, "cannot create an audited uninstall recovery decision");
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    std::vector<BYTE> storage(needed);
    const bool read = needed && GetTokenInformation(token, TokenUser, storage.data(), needed, &needed);
    CloseHandle(token);
    if (!read) return fail(error, "cannot identify the administrator for the uninstall recovery decision");
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(storage.data())->User.Sid, &sid))
        return fail(error, "cannot encode the administrator SID for the uninstall recovery decision");
    const int required = WideCharToMultiByte(CP_UTF8, 0, sid, -1, nullptr, 0, nullptr, nullptr);
    std::string actor(required > 0 ? static_cast<size_t>(required) : 0, '\0');
    const bool converted = required > 1 &&
        WideCharToMultiByte(CP_UTF8, 0, sid, -1, actor.data(), required, nullptr, nullptr) != 0;
    LocalFree(sid);
    if (!converted) return fail(error, "cannot encode the administrator SID for the uninstall recovery decision");
    actor.pop_back();
    static constexpr char hex[] = "0123456789abcdef";
    ack.decision_id.clear();
    for (unsigned char b : raw) { ack.decision_id.push_back(hex[b >> 4]); ack.decision_id.push_back(hex[b & 15]); }
    ack.actor_sid = std::move(actor);
    ack.acknowledged_at = virtual_display_timestamp_utc();
    return true;
}
bool append(HANDLE file, Frame& frame, uint64_t sequence, std::string* error) {
    const bool legacy = frame.magic == kMagicV1;
    frame.sequence = sequence;
    const void* data = &frame;
    DWORD size = sizeof(frame);
    std::unique_ptr<FrameV1> old_storage;
    std::unique_ptr<FrameV2> previous_storage;
    if (legacy) {
        old_storage = std::make_unique<FrameV1>();
        auto& old = *old_storage;
        old.sequence = sequence;
        std::copy(std::begin(frame.operation_id), std::end(frame.operation_id), old.operation_id);
        old.phase = frame.phase; old.baseline = frame.baseline; old.observed = frame.observed; old.audit = frame.audit;
        old.checksum = checksum(old); data = &old; size = sizeof(old);
    } else if (frame.magic == kMagicV2) {
        previous_storage = std::make_unique<FrameV2>();
        auto& previous = *previous_storage;
        previous.sequence = sequence;
        std::copy(std::begin(frame.operation_id), std::end(frame.operation_id), previous.operation_id);
        previous.phase = frame.phase; previous.baseline = frame.baseline; previous.observed = frame.observed;
        previous.audit = frame.audit; previous.restore = frame.restore;
        previous.checksum = checksum(previous); data = &previous; size = sizeof(previous);
    } else {
        frame.magic = kMagic; frame.bytes = sizeof(Frame); frame.checksum = checksum(frame);
    }
    LARGE_INTEGER end{};
    DWORD written = 0;
    if (!SetFilePointerEx(file, end, nullptr, FILE_END) ||
        !WriteFile(file, data, size, &written, nullptr) || written != size ||
        !FlushFileBuffers(file))
        return fail(error, "cannot durably update the uninstall lifecycle journal; driver operations remain blocked");
    return true;
}
} // namespace

bool capture_display_driver_restore_baseline(const std::string& verified_package_sha256,
    VirtualDisplayProbe& inventory, DisplayDriverRestoreBaseline& baseline, std::string* error,
    const std::function<VirtualDisplayProbe()>& read, const DisplayDriverRuntimeReader& runtime,
    const std::function<bool(VirtualDisplayInstallRecord*)>& ownership,
    const DisplayUninstallTopologyReader& topology) {
    inventory = {}; baseline = {};
    const auto observe = [&] { return read ? read() : probe_virtual_display(); };
    const auto read_runtime = [&](const auto& ids, auto& states) {
        return runtime ? runtime(ids, states, error) : read_virtual_display_adapter_runtime(ids, states, error);
    };
    const auto read_owner = [&](auto& record) {
        return ownership ? ownership(&record) : read_install_record(&record);
    };
    const auto read_topology = [&](auto& bytes) {
        return topology ? topology(bytes, error) : capture_display_uninstall_topology(bytes, error);
    };
    const auto first = observe();
    if (!same_virtual_display_inventory(first, first) || !first.adapter_present || !first.service_registered)
        return fail(error, "cannot snapshot an incomplete installed-driver inventory before uninstall");
    DisplayDriverRestoreBaseline candidate;
    std::vector<VirtualDisplayAdapterRuntime> second_runtime;
    std::vector<uint8_t> second_topology;
    VirtualDisplayInstallRecord first_owner, second_owner;
    if (!read_topology(candidate.topology) || !read_runtime(first.adapter_instances, candidate.adapters) ||
        !read_owner(first_owner) || !read_runtime(first.adapter_instances, second_runtime) ||
        !read_owner(second_owner) || !read_topology(second_topology))
        return fail(error, "cannot read complete desktop, runtime and ownership evidence before uninstall");
    const auto second = observe();
    candidate.package_sha256 = verified_package_sha256;
    candidate.ownership_json = virtual_display_install_json(first_owner);
    if (!same_virtual_display_inventory(first, second) || candidate.adapters != second_runtime ||
        !same_display_uninstall_topology(candidate.topology, second_topology) ||
        candidate.ownership_json != virtual_display_install_json(second_owner) ||
        !restore_baseline_valid(first, candidate))
        return fail(error, "uninstall baseline is unstable or lacks matching owned-package provenance");
    inventory = second; baseline = std::move(candidate);
    if (error) error->clear();
    return true;
}

DisplayDriverCompensationAssessment assess_display_driver_compensation(
    const DisplayDriverLifecycleState& state, bool command_pending,
    const VirtualDisplayProbe& current, const std::vector<VirtualDisplayAdapterRuntime>& runtime,
    const std::string& verified_package_sha256, const VirtualDisplayInstallRecord& ownership,
    const std::vector<uint8_t>& current_topology) {
    using Class = DisplayDriverCompensationClass;
    const auto result = [](Class classification, const char* detail) {
        return DisplayDriverCompensationAssessment{classification, {}, detail};
    };
    if (command_pending) return result(Class::PendingCommand, "resolve the pending command before considering compensation");
    if (!same_virtual_display_inventory(current, current))
        return result(Class::IdentityConflict, "current inventory is incomplete or conflicting");
    if ((state.phase == DisplayDriverLifecyclePhase::RemoveIntent ||
         state.phase == DisplayDriverLifecyclePhase::RemoveConfirmed) && removed_inventory(current))
        return result(Class::DriverRemoved, "driver removal is observed; do not reinstall as compensation");
    if (!state.has_restore_baseline || !restore_baseline_valid(state.baseline, state.restore_baseline) ||
        (state.phase != DisplayDriverLifecyclePhase::StopConfirmed && state.phase != DisplayDriverLifecyclePhase::RemoveIntent))
        return result(Class::InsufficientBaseline, "the lifecycle lacks a complete eligible restore baseline");
    VirtualDisplayInstallRecord original;
    if (!parse_virtual_display_install_json(state.restore_baseline.ownership_json, &original, nullptr))
        return result(Class::InsufficientBaseline, "original ownership cannot be decoded");
    auto actual = ownership;
    // Failure diagnostics are expected to change after an unsuccessful uninstall;
    // provider, install transaction, package, owner and install time must not.
    original.last_error.clear(); actual.last_error.clear();
    if (verified_package_sha256 != state.restore_baseline.package_sha256 ||
        virtual_display_install_json(original) != virtual_display_install_json(actual) ||
        !abandoned_inventory_valid(state.baseline, current))
        return result(Class::IdentityConflict, "original package, ownership or device identity changed");
    if (!same_driver_identity(state.baseline, current))
        return result(Class::PartialRemoval, "only part of the original driver remains; exact repair is required");
    if (!runtime_matches(current, runtime))
        return result(Class::InsufficientBaseline, "current adapter runtime is incomplete or mismatched");
    DisplayDriverCompensationAssessment assessment;
    for (size_t i = 0; i < runtime.size(); ++i) {
        const auto& before = state.restore_baseline.adapters[i];
        if ((before.status | runtime[i].status) & DN_HAS_PROBLEM)
            return result(Class::InsufficientBaseline, "adapter problem state requires explicit repair review");
        const bool was_running = (before.status & DN_STARTED) != 0;
        const bool is_running = (runtime[i].status & DN_STARTED) != 0;
        if (!was_running && is_running)
            return result(Class::IdentityConflict, "an originally stopped adapter was started outside this recovery");
        if (was_running && !is_running) assessment.stopped_originally_running.push_back(before.instance);
    }
    assessment.desktop = assess_display_uninstall_desktop(state.restore_baseline.topology, current_topology,
        state.baseline.monitor_instances);
    using Desktop = DisplayUninstallDesktopCheck;
    if (assessment.desktop.classification == Desktop::EvidenceMissing ||
        assessment.desktop.classification == Desktop::ContextChanged ||
        assessment.desktop.classification == Desktop::LayoutChanged) {
        assessment.stopped_originally_running.clear();
        assessment.classification = assessment.desktop.classification == Desktop::EvidenceMissing
            ? Class::InsufficientBaseline : Class::IdentityConflict;
        assessment.detail = assessment.desktop.detail;
        return assessment;
    }
    DisplayUninstallTopology observed_desktop;
    if (!decode_display_uninstall_topology(current_topology, observed_desktop, nullptr))
        return result(Class::InsufficientBaseline, "current desktop cannot be decoded");
    for (const auto& id : observed_desktop.instances) {
        if (std::binary_search(state.baseline.monitor_instances.begin(), state.baseline.monitor_instances.end(), id) &&
            !std::binary_search(current.monitor_instances.begin(), current.monitor_instances.end(), id))
            return result(Class::IdentityConflict, "an active original virtual output is absent from the current PnP inventory");
    }
    if (!assessment.stopped_originally_running.empty()) {
        assessment.classification = Class::AdapterRestoreRequired;
        assessment.detail = "originally running adapters remain stopped; no compensation is authorized by this assessment";
    } else if (current.monitor_instances != state.baseline.monitor_instances ||
        !assessment.desktop.missing_original_virtual_outputs.empty()) {
        assessment.classification = Class::OutputRestoreRequired;
        assessment.detail = "original output identities still need exact restoration";
    } else {
        assessment.classification = Class::LayoutVerificationRequired;
        assessment.detail = "runtime, inventory and desktop match this observation; durable rollback confirmation is still required";
    }
    return assessment;
}

const char* display_driver_compensation_class_name(DisplayDriverCompensationClass classification) {
    using Class = DisplayDriverCompensationClass;
    switch (classification) {
    case Class::PendingCommand: return "pending-command";
    case Class::InsufficientBaseline: return "insufficient-baseline";
    case Class::IdentityConflict: return "identity-conflict";
    case Class::PartialRemoval: return "partial-removal";
    case Class::DriverRemoved: return "driver-removed";
    case Class::AdapterRestoreRequired: return "adapter-restore-required";
    case Class::OutputRestoreRequired: return "output-restore-required";
    case Class::LayoutVerificationRequired: return "layout-verification-required";
    case Class::PendingDesktopRecovery: return "pending-desktop-recovery";
    }
    return "unknown";
}

bool diagnose_display_driver_lifecycle_store(const std::wstring& path,
    DisplayDriverCompensationAssessment& assessment, std::string* error,
    const std::function<VirtualDisplayProbe()>& read, const DisplayDriverRuntimeReader& runtime,
    const std::function<bool(VirtualDisplayInstallRecord*)>& ownership,
    const std::function<bool(std::string*, std::string*)>& package,
    const DisplayUninstallTopologyReader& topology,
    const std::function<bool(std::string*)>& desktop_recovery_idle, std::string* operation_id) {
    using Class = DisplayDriverCompensationClass;
    assessment = {};
    if (operation_id) operation_id->clear();
    if (error) error->clear();
    const auto report = [&](Class classification, const std::string& detail) {
        assessment = {classification, {}, detail};
        return true;
    };
    if (path != display_driver_lifecycle_pending_path())
        return fail(error, "uninstall diagnostic path is fixed to the protected machine-state location");
    const auto directory = std::filesystem::path(path).parent_path().wstring();
    LifecycleTransactionGate gate;
    // OPEN_EXISTING and read-only access: diagnosis must never create or harden
    // machine state, even when the original journal/gate is missing.
    if (!gate.acquire(directory, error, true)) return false;
    if (!display_driver_compensation_disk_idle(error)) return false;
    const auto command_attributes = GetFileAttributesW(display_driver_pending_path().c_str());
    if (command_attributes != INVALID_FILE_ATTRIBUTES)
        return report(Class::PendingCommand, "resolve the pending command before considering compensation");
    const DWORD command_error = GetLastError();
    if (command_error != ERROR_FILE_NOT_FOUND && command_error != ERROR_PATH_NOT_FOUND)
        return fail(error, "cannot inspect the driver command pending record for diagnosis");

    LifecycleHandle file;
    file.value = CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file.value == INVALID_HANDLE_VALUE)
        return fail(error, "uninstall diagnostic journal is absent, inaccessible or still held by its owner");
    DisplayDriverLifecycleState lifecycle_state;
    if (!identity_matches(file.value, path, error) ||
        !load_display_driver_lifecycle_store(file.value, lifecycle_state, error)) return false;
    if (operation_id) *operation_id = lifecycle_state.operation_id;

    const auto observe = [&] { return read ? read() : probe_virtual_display(); };
    const auto first = observe();
    if (!same_virtual_display_inventory(first, first))
        return report(Class::IdentityConflict, "current inventory is incomplete or conflicting");
    const bool removed = (lifecycle_state.phase == DisplayDriverLifecyclePhase::RemoveIntent ||
        lifecycle_state.phase == DisplayDriverLifecyclePhase::RemoveConfirmed) && removed_inventory(first);
    const bool eligible = lifecycle_state.has_restore_baseline &&
        (lifecycle_state.phase == DisplayDriverLifecyclePhase::StopConfirmed ||
         lifecycle_state.phase == DisplayDriverLifecyclePhase::RemoveIntent);
    if (removed || !eligible) {
        if (!same_virtual_display_inventory(first, observe()))
            return report(Class::IdentityConflict, "uninstall diagnostic inventories changed during observation");
        assessment = assess_display_driver_compensation(lifecycle_state, false, first, {}, {}, {});
        return true;
    }
    if (lifecycle_state.restore_baseline.topology.empty()) {
        if (!same_virtual_display_inventory(first, observe()))
            return report(Class::IdentityConflict, "uninstall diagnostic inventories changed during observation");
        return report(Class::InsufficientBaseline, "the uninstall has no original desktop snapshot; current login data cannot replace it");
    }
    DisplayUninstallTopology original_desktop;
    if (!decode_display_uninstall_topology(lifecycle_state.restore_baseline.topology, original_desktop, error)) return false;
    if (!original_desktop.desktop.has_boot_id) {
        if (!same_virtual_display_inventory(first, observe()))
            return report(Class::IdentityConflict, "uninstall diagnostic inventories changed during observation");
        return report(Class::InsufficientBaseline, "the original desktop lacks boot evidence; current login data cannot upgrade this uninstall");
    }
    std::string recovery_detail;
    const auto read_desktop_idle = [&] {
        recovery_detail.clear();
        return desktop_recovery_idle ? desktop_recovery_idle(&recovery_detail)
            : !display_recovery_store_pending(&recovery_detail) && recovery_detail.empty();
    };
    if (!read_desktop_idle())
        return report(Class::PendingDesktopRecovery, "another topology or persistent-mode recovery is pending or cannot be inspected" +
            (recovery_detail.empty() ? std::string() : ": " + recovery_detail));

    VirtualDisplayInstallRecord first_owner, second_owner;
    const auto read_owner = [&](auto& record) {
        return ownership ? ownership(&record) : read_install_record(&record);
    };
    if (!read_owner(first_owner))
        return report(Class::InsufficientBaseline, "current installation ownership cannot be read");
    VirtualDisplayPackageGuard package_guard;
    std::string digest, detail;
    const bool package_ok = package ? package(&digest, &detail)
        : verify_virtual_display_package(default_virtual_display_package_dir(), &detail,
            nullptr, &digest, &package_guard) == VirtualDisplayPackageStatus::Ok && package_guard.active();
    if (!package_ok || !valid_digest(digest))
        return report(Class::InsufficientBaseline, "verified recovery package is unavailable" +
            (detail.empty() ? std::string() : ": " + detail));
    std::vector<uint8_t> first_topology, second_topology;
    const auto read_topology = [&](auto& bytes) {
        return topology ? topology(bytes, &detail) : capture_display_uninstall_topology(bytes, &detail);
    };
    if (!lifecycle_state.restore_baseline.topology.empty() && !read_topology(first_topology))
        return report(Class::InsufficientBaseline, "current desktop cannot be read completely");
    std::vector<VirtualDisplayAdapterRuntime> first_runtime, second_runtime;
    const auto read_runtime = [&](auto& states) {
        return runtime ? runtime(first.adapter_instances, states, &detail)
            : read_virtual_display_adapter_runtime(first.adapter_instances, states, &detail);
    };
    // Partial removal needs exact repair; absent devnodes must not be queried
    // as though all original adapters still existed.
    if (same_driver_identity(lifecycle_state.baseline, first) &&
        (!read_runtime(first_runtime) || !read_runtime(second_runtime)))
        return report(Class::InsufficientBaseline, "current adapter runtime cannot be read completely");
    if (!read_owner(second_owner))
        return report(Class::InsufficientBaseline, "current installation ownership cannot be rechecked");
    if (!lifecycle_state.restore_baseline.topology.empty() && !read_topology(second_topology))
        return report(Class::InsufficientBaseline, "current desktop cannot be rechecked");
    if (!read_desktop_idle())
        return report(Class::PendingDesktopRecovery, "topology or persistent-mode recovery became pending during diagnosis" +
            (recovery_detail.empty() ? std::string() : ": " + recovery_detail));
    const auto second = observe();
    if (!same_virtual_display_inventory(first, second) || first_runtime != second_runtime ||
        (!lifecycle_state.restore_baseline.topology.empty() &&
            !same_display_uninstall_topology(first_topology, second_topology)) ||
        virtual_display_install_json(first_owner) != virtual_display_install_json(second_owner))
        return report(Class::IdentityConflict, "inventory, runtime, desktop or ownership changed during uninstall diagnosis");
    assessment = assess_display_driver_compensation(lifecycle_state, false, second, second_runtime, digest, second_owner, second_topology);
    return true;
}

std::string new_display_driver_lifecycle_id(std::string* error) {
    unsigned char raw[16]{};
    if (BCryptGenRandom(nullptr, raw, sizeof(raw), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        fail(error, "cannot generate the uninstall lifecycle identifier");
        return {};
    }
    static constexpr char hex[] = "0123456789abcdef";
    std::string id;
    id.reserve(32);
    for (unsigned char b : raw) { id.push_back(hex[b >> 4]); id.push_back(hex[b & 15]); }
    return id;
}

HANDLE create_display_driver_lifecycle_store(const std::wstring& path, const std::string& operation_id,
    const VirtualDisplayProbe& baseline, std::string* error, const DisplayDriverRestoreBaseline* restore_baseline) {
    auto initial_storage = std::make_unique<Frame>();
    auto& initial = *initial_storage;
    if (restore_baseline && !pack_restore(baseline, *restore_baseline, initial.restore)) {
        fail(error, "cannot persist an incomplete uninstall restore baseline");
        return INVALID_HANDLE_VALUE;
    }
    if (restore_baseline && !restore_baseline->topology.empty()) {
        DisplayUninstallTopology desktop;
        if (restore_baseline->topology.size() > sizeof(initial.topology) ||
            !decode_display_uninstall_topology(restore_baseline->topology, desktop, error)) {
            fail(error, "cannot persist invalid uninstall desktop evidence");
            return INVALID_HANDLE_VALUE;
        }
        initial.topology_bytes = static_cast<UINT>(restore_baseline->topology.size());
        std::copy(restore_baseline->topology.begin(), restore_baseline->topology.end(), initial.topology);
    }
    if (path != display_driver_lifecycle_pending_path()) {
        fail(error, "uninstall lifecycle journal path is fixed to the protected machine-state location");
        return INVALID_HANDLE_VALUE;
    }
    const auto directory = std::filesystem::path(path).parent_path().wstring();
    if (!hex_id(operation_id) || !same_virtual_display_inventory(baseline, baseline) ||
        !baseline.adapter_present || !baseline.service_registered || !baseline.scan_error.empty() ||
        !machine_state_directory_trusted(directory, error))
        return INVALID_HANDLE_VALUE;
    LifecycleTransactionGate gate;
    if (!gate.acquire(directory, error)) return INVALID_HANDLE_VALUE;
    if (!display_driver_compensation_disk_idle(error)) return INVALID_HANDLE_VALUE;
    const auto command_attributes = GetFileAttributesW(display_driver_pending_path().c_str());
    if (command_attributes != INVALID_FILE_ATTRIBUTES) {
        fail(error, "a durable driver command already owns the machine transaction gate");
        return INVALID_HANDLE_VALUE;
    }
    const DWORD command_error = GetLastError();
    if (command_error != ERROR_FILE_NOT_FOUND && command_error != ERROR_PATH_NOT_FOUND) {
        fail(error, "cannot inspect the durable driver command journal");
        return INVALID_HANDLE_VALUE;
    }
    std::wstring staged;
    HANDLE file = create_staged_machine_state_file(path, staged, error);
    if (file == INVALID_HANDLE_VALUE) return file;
    if (!copy(initial.operation_id, sizeof(initial.operation_id), operation_id) ||
        !pack_display_inventory(baseline, initial.baseline) || !pack_display_inventory(baseline, initial.observed) ||
        !append(file, initial, 1, error)) {
        discard_staged_machine_state_file(file, staged);
        CloseHandle(file); return INVALID_HANDLE_VALUE;
    }
    if (!publish_staged_machine_state_file(file, staged, path, error)) {
        discard_staged_machine_state_file(file, staged);
        CloseHandle(file); return INVALID_HANDLE_VALUE;
    }
    return file;
}

HANDLE open_display_driver_lifecycle_store(const std::wstring& path, const std::string& operation_id,
    std::string* error) {
    if (path != display_driver_lifecycle_pending_path()) {
        fail(error, "uninstall lifecycle journal path is fixed to the protected machine-state location");
        return INVALID_HANDLE_VALUE;
    }
    if (!machine_state_directory_trusted(std::filesystem::path(path).parent_path().wstring(), error))
        return INVALID_HANDLE_VALUE;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        fail(error, ("uninstall lifecycle journal is absent, inaccessible or held by another process (" +
            std::to_string(code) + ")").c_str());
        return file;
    }
    if (!identity_matches(file, path, error)) { CloseHandle(file); return INVALID_HANDLE_VALUE; }
    DisplayDriverLifecycleState lifecycle_state;
    if (!load_display_driver_lifecycle_store(file, lifecycle_state, error)) {
        CloseHandle(file);
        return INVALID_HANDLE_VALUE;
    }
    if (lifecycle_state.operation_id != operation_id) {
        fail(error, "requested operation ID differs from the pending uninstall lifecycle");
        CloseHandle(file); return INVALID_HANDLE_VALUE;
    }
    return file;
}

bool load_display_driver_lifecycle_store(HANDLE file, DisplayDriverLifecycleState& out, std::string* error) {
    auto frame_storage = std::make_unique<Frame>();
    auto& frame = *frame_storage;
    uint64_t count = 0;
    if (!read_all(file, frame, count, error)) return false;
    if (!inventory_valid(frame.baseline, out.baseline) || !inventory_valid(frame.observed, out.observed))
        return fail(error, "uninstall lifecycle inventory could not be decoded");
    out.operation_id = frame.operation_id;
    out.phase = frame.phase;
    if (!unpack_restore(out.baseline, frame.restore, out.restore_baseline, out.has_restore_baseline))
        return fail(error, "uninstall restore baseline could not be decoded");
    out.restore_baseline.topology.assign(frame.topology, frame.topology + frame.topology_bytes);
    if (!unpack_audit(frame.audit, out.acknowledgment, &out.has_acknowledgment))
        return fail(error, "uninstall lifecycle audit record is invalid");
    return true;
}

bool validate_display_driver_lifecycle_capability(HANDLE file, const std::string& operation_id,
    DisplayDriverAction action, std::string* error) {
    if (!display_driver_compensation_disk_idle(error)) return false;
    const auto path = path_of(file);
    if (path.empty() || !identity_matches(file, display_driver_lifecycle_pending_path(), error)) return false;
    DisplayDriverLifecycleState lifecycle_state;
    if (!load_display_driver_lifecycle_store(file, lifecycle_state, error) ||
        lifecycle_state.operation_id != operation_id)
        return fail(error, "uninstall lifecycle capability does not match its durable operation identity");
    const bool phase_matches =
        (action == DisplayDriverAction::Stop && lifecycle_state.phase == DisplayDriverLifecyclePhase::StopIntent) ||
        (action == DisplayDriverAction::Remove && lifecycle_state.phase == DisplayDriverLifecyclePhase::RemoveIntent);
    return phase_matches || fail(error, "uninstall lifecycle phase does not authorize this driver command");
}

bool validate_display_driver_lifecycle_reference(const std::wstring& path,
    const std::string& operation_id, DisplayDriverAction action, std::string* error) {
    if (!display_driver_compensation_disk_idle(error)) return false;
    if (path != display_driver_lifecycle_pending_path() || !hex_id(operation_id))
        return fail(error, "driver command lifecycle reference is invalid");
    const auto directory = std::filesystem::path(path).parent_path().wstring();
    if (!machine_state_directory_trusted(directory, error)) return false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return fail(error, "the referenced uninstall lifecycle is absent or inaccessible");
    const bool identity_ok = identity_matches(file, path, error);
    DisplayDriverLifecycleState lifecycle_state;
    const bool loaded = identity_ok && load_display_driver_lifecycle_store(file, lifecycle_state, error);
    CloseHandle(file);
    if (!loaded) return false;
    if (lifecycle_state.operation_id != operation_id)
        return fail(error, "driver command operation ID does not match the pending uninstall lifecycle");
    const bool phase_matches =
        (action == DisplayDriverAction::Stop && lifecycle_state.phase == DisplayDriverLifecyclePhase::StopIntent) ||
        (action == DisplayDriverAction::Remove && lifecycle_state.phase == DisplayDriverLifecyclePhase::RemoveIntent);
    return phase_matches || fail(error, "uninstall lifecycle phase does not authorize this driver command");
}

bool append_display_driver_lifecycle_store(HANDLE file, DisplayDriverLifecyclePhase phase,
    const VirtualDisplayProbe& observed, std::string* error,
    const DisplayDriverLifecycleAcknowledgment* acknowledgment) {
    if (!display_driver_compensation_disk_idle(error)) return false;
    auto last_storage = std::make_unique<Frame>();
    auto& last = *last_storage;
    uint64_t count = 0;
    if (!read_all(file, last, count, error) || count >= 4 ||
        !same_virtual_display_inventory(observed, observed) || observed.scan_error.size())
        return fail(error, "cannot append an incomplete uninstall lifecycle observation");
    const bool allowed =
        (last.phase == DisplayDriverLifecyclePhase::StopIntent &&
            (phase == DisplayDriverLifecyclePhase::StopConfirmed || phase == DisplayDriverLifecyclePhase::Abandoned)) ||
        (last.phase == DisplayDriverLifecyclePhase::StopConfirmed &&
            (phase == DisplayDriverLifecyclePhase::RemoveIntent || phase == DisplayDriverLifecyclePhase::Abandoned)) ||
        (last.phase == DisplayDriverLifecyclePhase::RemoveIntent &&
            (phase == DisplayDriverLifecyclePhase::RemoveConfirmed || phase == DisplayDriverLifecyclePhase::Abandoned));
    if (!allowed) return fail(error, "uninstall lifecycle phase transition is invalid");
    VirtualDisplayProbe baseline;
    if (!inventory_valid(last.baseline, baseline)) return fail(error, "uninstall lifecycle baseline is invalid");
    auto next_storage = std::make_unique<Frame>(last);
    auto& next = *next_storage;
    next.phase = phase;
    if (!pack_display_inventory(observed, next.observed)) return fail(error, "cannot encode uninstall lifecycle observation");
    if (phase == DisplayDriverLifecyclePhase::StopConfirmed) {
        if (last.phase != DisplayDriverLifecyclePhase::StopIntent || !stopped_inventory(baseline, observed))
            return fail(error, "stop confirmation does not match the original adapter inventory");
    } else if (phase == DisplayDriverLifecyclePhase::RemoveIntent) {
        VirtualDisplayProbe prior;
        if (last.phase != DisplayDriverLifecyclePhase::StopConfirmed ||
            !inventory_valid(last.observed, prior) || !same_virtual_display_inventory(prior, observed) ||
            observed.active_monitors)
            return fail(error, "remove intent must preserve the confirmed stopped inventory");
    } else if (phase == DisplayDriverLifecyclePhase::RemoveConfirmed) {
        if (last.phase != DisplayDriverLifecyclePhase::RemoveIntent || !removed_inventory(observed))
            return fail(error, "remove confirmation still observes installed driver devices");
    }
    if (phase == DisplayDriverLifecyclePhase::Abandoned) {
        if (!acknowledgment || !pack_audit(*acknowledgment, next.audit) || !audit_valid(next.audit, phase))
            return fail(error, "abandoning an incomplete uninstall requires a valid administrator audit decision");
        if (!abandoned_inventory_valid(baseline, observed))
            return fail(error, "current driver identity differs from the captured uninstall baseline");
    }
    if (!append(file, next, count + 1, error)) return false;
    return true;
}

bool retire_display_driver_lifecycle_store(HANDLE file, std::string* error) {
    if (!display_driver_compensation_disk_idle(error)) return false;
    DisplayDriverLifecycleState lifecycle_state;
    if (!load_display_driver_lifecycle_store(file, lifecycle_state, error) ||
        (lifecycle_state.phase != DisplayDriverLifecyclePhase::RemoveConfirmed &&
         lifecycle_state.phase != DisplayDriverLifecyclePhase::Abandoned))
        return fail(error, "cannot retire an incomplete uninstall lifecycle");
    const auto path = path_of(file);
    if (path.empty()) return fail(error, "cannot resolve the uninstall lifecycle journal path");
    const auto destination = path + L".last";
    if (!machine_state_file_trusted(destination, error)) return false;
    std::vector<BYTE> storage(sizeof(FILE_RENAME_INFO) + (destination.size() + 1) * sizeof(wchar_t));
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    rename->ReplaceIfExists = TRUE;
    rename->FileNameLength = static_cast<DWORD>(destination.size() * sizeof(wchar_t));
    std::copy(destination.c_str(), destination.c_str() + destination.size() + 1, rename->FileName);
    return (FlushFileBuffers(file) && SetFileInformationByHandle(file, FileRenameInfo, rename,
        static_cast<DWORD>(storage.size()))) || fail(error, "cannot retire the uninstall lifecycle record; it remains pending");
}

bool recover_display_driver_lifecycle_store(const std::wstring& path, std::string* error,
    bool acknowledge_abandoned, const std::function<VirtualDisplayProbe()>& read,
    DisplayDriverLifecycleAcknowledgment* acknowledgment,
    const std::function<bool(const std::vector<std::wstring>&, std::string*)>& stopped) {
    if (path != display_driver_lifecycle_pending_path())
        return fail(error, "uninstall lifecycle recovery path is fixed to the protected machine-state location");
    const auto directory = std::filesystem::path(path).parent_path().wstring();
    if (!machine_state_directory_trusted(directory, error)) return false;
    LifecycleTransactionGate gate;
    if (!gate.acquire(directory, error)) return false;
    if (!display_driver_compensation_disk_idle(error)) return false;
    LifecycleHandle command_pending;
    command_pending.value = CreateFileW(display_driver_pending_path().c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (command_pending.value != INVALID_HANDLE_VALUE)
        return fail(error, "a driver command is still pending; resolve it before the uninstall lifecycle");
    if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND)
        return fail(error, "cannot inspect the driver command pending record");

    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return fail(error, "uninstall lifecycle journal is absent, inaccessible or still held by its owner");
    struct Close { HANDLE file; ~Close() { CloseHandle(file); } } close{file};
    if (!identity_matches(file, path, error)) return false;
    DisplayDriverLifecycleState lifecycle_state;
    if (!load_display_driver_lifecycle_store(file, lifecycle_state, error)) return false;
    if (lifecycle_state.phase == DisplayDriverLifecyclePhase::RemoveConfirmed ||
        lifecycle_state.phase == DisplayDriverLifecyclePhase::Abandoned) {
        if (lifecycle_state.has_acknowledgment && acknowledgment) *acknowledgment = lifecycle_state.acknowledgment;
        return retire_display_driver_lifecycle_store(file, error);
    }
    const auto observe = [&] { return read ? read() : probe_virtual_display(); };
    const auto first = observe();
    const bool stop_candidate = lifecycle_state.phase == DisplayDriverLifecyclePhase::StopIntent &&
        same_virtual_display_inventory(first, first) && stopped_inventory(lifecycle_state.baseline, first);
    std::string stop_error;
    // PnP identity and devnode status are separate reads. Confirm the original
    // adapters between complete inventories, just as the command effect path
    // does; an installed, running headless adapter can also have zero monitors.
    const bool stop_confirmed = stop_candidate && (stopped
        ? stopped(first.adapter_instances, &stop_error)
        : virtual_display_adapters_stopped(first.adapter_instances, &stop_error));
    const auto second = observe();
    if (!same_virtual_display_inventory(first, second))
        return fail(error, "complete uninstall recovery scans failed or disagreed; lifecycle remains pending");
    if (lifecycle_state.phase == DisplayDriverLifecyclePhase::RemoveIntent && removed_inventory(second)) {
        if (!append_display_driver_lifecycle_store(file, DisplayDriverLifecyclePhase::RemoveConfirmed,
                second, error) || !retire_display_driver_lifecycle_store(file, error)) return false;
        return true;
    }
    if (stop_confirmed) {
        if (!append_display_driver_lifecycle_store(file, DisplayDriverLifecyclePhase::StopConfirmed,
                second, error) || !load_display_driver_lifecycle_store(file, lifecycle_state, error)) return false;
    }
    if (!acknowledge_abandoned && stop_candidate && !stop_confirmed) {
        if (error) *error = "uninstall adapter stop is not confirmed; lifecycle remains pending" +
            (stop_error.empty() ? std::string() : ": " + stop_error);
        return false;
    }
    if (!acknowledge_abandoned)
        return fail(error, "uninstall stopped or may be partial; driver state is retained and pending. "
            "Use --acknowledge-abandoned-uninstall only after reviewing the stable inventory");
    DisplayDriverLifecycleAcknowledgment decision;
    if (!make_ack(decision, error) ||
        !append_display_driver_lifecycle_store(file, DisplayDriverLifecyclePhase::Abandoned,
            second, error, &decision) ||
        !retire_display_driver_lifecycle_store(file, error)) return false;
    if (acknowledgment) *acknowledgment = std::move(decision);
    return true;
}
bool display_adapter_execution_result_valid(const DisplayAdapterExecutionResult& result) {
    using Submission = DisplayAdapterRestoreSubmission;
    const auto& request = result.request;
    const bool empty_request = request.submission == Submission::NotSubmitted && !request.system_error &&
        !request.install_flags_known && !request.restart_required;
    if (!result.recorded)
        return !result.worker_exit_known && !result.worker_exit_code && !result.receipt_valid && empty_request;
    if (!result.worker_exit_known && result.worker_exit_code) return false;
    if (!result.receipt_valid) return empty_request;
    if (!result.worker_exit_known || (request.restart_required && !request.install_flags_known)) return false;
    switch (request.submission) {
    case Submission::NotSubmitted: return !result.worker_exit_code && !request.install_flags_known && !request.restart_required;
    case Submission::WorkerNeverStarted:
        return result.worker_exit_code == kDisplayCompensationWorkerNeverStartedExitCode &&
            !request.system_error && !request.install_flags_known && !request.restart_required;
    case Submission::Submitted: return !result.worker_exit_code && !request.system_error && request.install_flags_known && !request.restart_required;
    case Submission::SubmissionFailed: return !result.worker_exit_code; // Preserve even an unhelpful zero OS error.
    case Submission::RestartRequired: return !result.worker_exit_code && !request.system_error && request.install_flags_known && request.restart_required;
    case Submission::ResultUnknown: return !result.worker_exit_code && !request.install_flags_known && !request.restart_required;
    default: return false;
    }
}
bool display_adapter_execution_allows_confirmation(const DisplayAdapterExecutionResult& result, std::string* error) {
    if (error) error->clear();
    if (!display_adapter_execution_result_valid(result) || !result.recorded || !result.receipt_valid)
        return fail(error, "adapter execution result is missing or untrusted; retain pending without replay");
    if (result.request.submission == DisplayAdapterRestoreSubmission::NotSubmitted)
        return fail(error, "adapter request was refused before submission; do not adopt an external effect or replay it");
    if (!result.request.install_flags_known)
        return fail(error, "adapter restart requirement is unknown; retain pending without replay");
    if (result.request.restart_required)
        return fail(error, "adapter request requires restart; the current boot cannot confirm its completion");
    return result.request.submission == DisplayAdapterRestoreSubmission::Submitted ||
        result.request.submission == DisplayAdapterRestoreSubmission::SubmissionFailed;
}
bool display_desktop_execution_result_valid(const DisplayDesktopExecutionResult& result) {
    using Submission = DisplayLayoutRestoreSubmission;
    const auto& request = result.request;
    const bool empty = request.submission == Submission::NotSubmitted && !request.system_error;
    if (!result.recorded) return !result.worker_exit_known && !result.worker_exit_code && !result.receipt_valid && empty;
    if (!result.worker_exit_known && result.worker_exit_code) return false;
    if (!result.receipt_valid) return empty;
    if (!result.worker_exit_known) return false;
    switch (request.submission) {
    case Submission::NotSubmitted: return !result.worker_exit_code;
    case Submission::WorkerNeverStarted:
        return result.worker_exit_code == kDisplayCompensationWorkerNeverStartedExitCode && !request.system_error;
    case Submission::AlreadyRestored:
    case Submission::Submitted: return !result.worker_exit_code && !request.system_error;
    case Submission::SubmissionFailed: return !result.worker_exit_code && request.system_error != ERROR_SUCCESS;
    default: return false;
    }
}
bool display_desktop_execution_allows_confirmation(const DisplayDesktopExecutionResult& result,
    bool layout, std::string* error) {
    if (error) error->clear();
    using Submission = DisplayLayoutRestoreSubmission;
    return (display_desktop_execution_result_valid(result) && result.recorded && result.receipt_valid &&
        (result.request.submission == Submission::AlreadyRestored ||
         (layout && (result.request.submission == Submission::Submitted || result.request.submission == Submission::SubmissionFailed)))) ||
        fail(error, "desktop request was refused or its result is untrusted; retain evidence without replay");
}
namespace compensation_detail {
using Phase = DisplayDriverCompensationPhase;
constexpr UINT kCompensationMagicV1 = 0x43444331; // Historical CDC1 is observation-only.
constexpr UINT kCompensationMagicV2 = 0x43444332; // CDC2 retains adapter request evidence.
constexpr UINT kCompensationMagic = 0x43444333; // CDC3 also retains output/layout request evidence.
// Each adapter and desktop stage may carry one durable, coordinator-proved
// never-started receipt followed by one safe same-stage retry.
constexpr uint64_t kMaxFrames = kMaxDisplayDriverCompensationFrames;
struct CompensationFrameV1 {
    UINT magic = kCompensationMagicV1, bytes = sizeof(CompensationFrameV1);
    uint64_t sequence = 0, previous_checksum = 0, lifecycle_checksum = 0;
    char operation_id[33]{};
    AuditFields authorization{};
    Phase phase = Phase::Authorized;
    uint32_t adapter_mask = 0, adapter_index = UINT32_MAX;
    PackedDisplayInventory inventory{};
    RestoreFields evidence{};
    UINT topology_bytes = 0;
    BYTE topology[65536]{};
    uint64_t checksum = 0;
};
struct ExecutionFields {
    UINT recorded = 0, worker_exit_known = 0, worker_exit_code = 0, receipt_valid = 0;
    UINT submission = 0, system_error = 0, flags_known = 0, restart = 0;
};
struct CompensationFrameV2 {
    UINT magic = kCompensationMagicV2, bytes = sizeof(CompensationFrameV2);
    uint64_t sequence = 0, previous_checksum = 0, lifecycle_checksum = 0;
    char operation_id[33]{};
    AuditFields authorization{};
    Phase phase = Phase::Authorized;
    uint32_t adapter_mask = 0, adapter_index = UINT32_MAX;
    PackedDisplayInventory inventory{};
    RestoreFields evidence{};
    UINT topology_bytes = 0;
    BYTE topology[65536]{};
    UINT reserved = 0; // Occupies the legacy alignment gap before its checksum.
    ExecutionFields execution{};
    uint64_t checksum = 0;
};
struct DesktopExecutionFields {
    UINT recorded = 0, worker_exit_known = 0, worker_exit_code = 0, receipt_valid = 0;
    UINT submission = 0, system_error = 0;
};
struct CompensationFrame {
    UINT magic = kCompensationMagic, bytes = sizeof(CompensationFrame);
    uint64_t sequence = 0, previous_checksum = 0, lifecycle_checksum = 0;
    char operation_id[33]{};
    AuditFields authorization{};
    Phase phase = Phase::Authorized;
    uint32_t adapter_mask = 0, adapter_index = UINT32_MAX;
    PackedDisplayInventory inventory{};
    RestoreFields evidence{};
    UINT topology_bytes = 0;
    BYTE topology[65536]{};
    UINT reserved = 0;
    ExecutionFields execution{};
    DesktopExecutionFields desktop_execution{};
    uint64_t checksum = 0;
};
static_assert(offsetof(CompensationFrame, execution) == offsetof(CompensationFrameV1, checksum));
static_assert(offsetof(CompensationFrame, desktop_execution) == offsetof(CompensationFrameV2, checksum));
uint64_t frame_checksum(const CompensationFrame& frame) {
    if (frame.magic == kCompensationMagicV2) {
        auto old_storage = std::make_unique<CompensationFrameV2>();
        auto& old = *old_storage;
        std::memcpy(&old, &frame, offsetof(CompensationFrameV2, checksum));
        return checksum(old);
    }
    if (frame.magic != kCompensationMagicV1) return checksum(frame);
    auto legacy_storage = std::make_unique<CompensationFrameV1>();
    auto& legacy = *legacy_storage;
    std::memcpy(&legacy, &frame, offsetof(CompensationFrameV1, checksum));
    return checksum(legacy);
}
bool unpack_execution(const ExecutionFields& fields, DisplayAdapterExecutionResult& result) {
    if (fields.recorded > 1 || fields.worker_exit_known > 1 || fields.receipt_valid > 1 || fields.flags_known > 1 || fields.restart > 1)
        return false;
    result = {fields.recorded != 0, fields.worker_exit_known != 0, fields.worker_exit_code, fields.receipt_valid != 0,
        {static_cast<DisplayAdapterRestoreSubmission>(fields.submission), fields.system_error, fields.flags_known != 0, fields.restart != 0}};
    return display_adapter_execution_result_valid(result);
}
bool pack_execution(const DisplayAdapterExecutionResult& result, ExecutionFields& fields) {
    if (!display_adapter_execution_result_valid(result)) return false;
    fields = {result.recorded ? 1u : 0u, result.worker_exit_known ? 1u : 0u, result.worker_exit_code, result.receipt_valid ? 1u : 0u,
        static_cast<UINT>(result.request.submission), result.request.system_error,
        result.request.install_flags_known ? 1u : 0u, result.request.restart_required ? 1u : 0u};
    return true;
}
bool unpack_desktop_execution(const DesktopExecutionFields& fields, DisplayDesktopExecutionResult& result) {
    if (fields.recorded > 1 || fields.worker_exit_known > 1 || fields.receipt_valid > 1) return false;
    result = {fields.recorded != 0, fields.worker_exit_known != 0, fields.worker_exit_code, fields.receipt_valid != 0,
        {static_cast<DisplayLayoutRestoreSubmission>(fields.submission), fields.system_error}};
    return display_desktop_execution_result_valid(result);
}
bool pack_desktop_execution(const DisplayDesktopExecutionResult& result, DesktopExecutionFields& fields) {
    if (!display_desktop_execution_result_valid(result)) return false;
    fields = {result.recorded ? 1u : 0u, result.worker_exit_known ? 1u : 0u, result.worker_exit_code, result.receipt_valid ? 1u : 0u,
        static_cast<UINT>(result.request.submission), result.request.system_error};
    return true;
}
bool source_state(HANDLE lifecycle, Frame& source, DisplayDriverLifecycleState& original, std::string* error,
    const std::wstring& expected_path = display_driver_lifecycle_pending_path()) {
    uint64_t count = 0;
    if (!identity_matches(lifecycle, expected_path, error) ||
        !read_all(lifecycle, source, count, error) ||
        !load_display_driver_lifecycle_store(lifecycle, original, error)) return false;
    return (source.magic == kMagic && original.has_restore_baseline && !original.restore_baseline.topology.empty() &&
        (original.phase == DisplayDriverLifecyclePhase::StopConfirmed || original.phase == DisplayDriverLifecyclePhase::RemoveIntent)) ||
        fail(error, "compensation requires a complete CDL3 baseline and a confirmed stop or pending removal");
}
bool eligible(const DisplayDriverLifecycleState& original, const DisplayDriverCompensationObservation& observed,
    DisplayDriverCompensationAssessment& assessment, std::string* error) {
    assessment = assess_display_driver_compensation(original, false, observed.inventory, observed.runtime,
        observed.verified_package_sha256, observed.ownership, observed.topology);
    using Class = DisplayDriverCompensationClass;
    return (assessment.classification == Class::AdapterRestoreRequired ||
        assessment.classification == Class::OutputRestoreRequired ||
        assessment.classification == Class::LayoutVerificationRequired) ||
        fail(error, "compensation evidence conflicts with the original devices, package, ownership or desktop");
}
uint32_t running_mask(const std::vector<VirtualDisplayAdapterRuntime>& runtime) {
    uint32_t mask = 0;
    for (size_t i = 0; i < runtime.size() && i < 16; ++i)
        if (runtime[i].status & DN_STARTED) mask |= uint32_t(1) << i;
    return mask;
}
bool encode_observation(const DisplayDriverCompensationObservation& observed, CompensationFrame& frame,
    std::string* error) {
    DisplayDriverRestoreBaseline restore;
    restore.adapters = observed.runtime;
    restore.package_sha256 = observed.verified_package_sha256;
    restore.ownership_json = virtual_display_install_json(observed.ownership);
    DisplayUninstallTopology desktop;
    if (!pack_display_inventory(observed.inventory, frame.inventory) ||
        !pack_restore(observed.inventory, restore, frame.evidence) ||
        observed.topology.size() > sizeof(frame.topology) ||
        !decode_display_uninstall_topology(observed.topology, desktop, error))
        return fail(error, "cannot encode complete compensation evidence");
    frame.topology_bytes = static_cast<UINT>(observed.topology.size());
    std::fill(std::begin(frame.topology), std::end(frame.topology), BYTE(0));
    std::copy(observed.topology.begin(), observed.topology.end(), frame.topology);
    return true;
}
bool decode_observation(const CompensationFrame& frame, DisplayDriverCompensationObservation& observed,
    std::string* error) {
    observed = {};
    DisplayDriverRestoreBaseline restore;
    bool present = false;
    if (!inventory_valid(frame.inventory, observed.inventory) ||
        !unpack_restore(observed.inventory, frame.evidence, restore, present) || !present ||
        frame.topology_bytes > sizeof(frame.topology) ||
        std::any_of(frame.topology + frame.topology_bytes, std::end(frame.topology), [](BYTE b) { return b != 0; }))
        return fail(error, "compensation observation is incomplete or malformed");
    observed.runtime = std::move(restore.adapters);
    PackedDisplayInventory canonical{};
    if (!pack_display_inventory(observed.inventory, canonical) ||
        std::memcmp(&canonical, &frame.inventory, sizeof(canonical)))
        return fail(error, "compensation inventory contains noncanonical identity bytes");
    observed.verified_package_sha256 = std::move(restore.package_sha256);
    observed.topology.assign(frame.topology, frame.topology + frame.topology_bytes);
    DisplayUninstallTopology desktop;
    return parse_virtual_display_install_json(restore.ownership_json, &observed.ownership, error) &&
        decode_display_uninstall_topology(observed.topology, desktop, error);
}
bool adapter_phase(Phase phase) {
    return phase == Phase::AdapterIntent || phase == Phase::AdapterDrained || phase == Phase::AdapterConfirmed;
}
bool validate_frame(const CompensationFrame& frame, const CompensationFrame* previous,
    const Frame& source, const DisplayDriverLifecycleState& original, uint32_t& confirmed, std::string* error) {
    const bool legacy = frame.magic == kCompensationMagicV1;
    const bool v2 = frame.magic == kCompensationMagicV2;
    if ((!legacy && ((!v2 && frame.magic != kCompensationMagic) || frame.reserved)) ||
        frame.bytes != (legacy ? sizeof(CompensationFrameV1) : v2 ? sizeof(CompensationFrameV2) : sizeof(frame)) ||
        (previous && frame.magic != previous->magic) ||
        frame.sequence != (previous ? previous->sequence + 1 : 1) || frame.sequence > kMaxFrames ||
        frame.checksum != frame_checksum(frame) || frame.previous_checksum != (previous ? previous->checksum : 0) ||
        frame.lifecycle_checksum != source.checksum || frame.operation_id[32] != '\0' ||
        std::string(frame.operation_id, 32) != original.operation_id ||
        !audit_valid(frame.authorization, DisplayDriverLifecyclePhase::Abandoned) ||
        frame.phase < Phase::Authorized || frame.phase > Phase::RollbackVerified)
        return fail(error, "compensation journal identity, authorization or frame chain is invalid");
    DisplayAdapterExecutionResult execution;
    const bool has_result = !legacy && (frame.phase == Phase::AdapterDrained || frame.phase == Phase::AdapterConfirmed);
    if (!unpack_execution(frame.execution, execution) || execution.recorded != has_result ||
        (!legacy && frame.phase == Phase::AdapterConfirmed &&
            (!display_adapter_execution_allows_confirmation(execution, error) || !previous ||
             std::memcmp(&frame.execution, &previous->execution, sizeof(frame.execution)))))
        return fail(error, "compensation request evidence is missing, changed or incompatible with its phase");
    DisplayDesktopExecutionResult desktop;
    const bool desktop_confirmed = frame.phase == Phase::OutputsConfirmed || frame.phase == Phase::LayoutConfirmed || frame.phase == Phase::RollbackVerified;
    const bool desktop_result = frame.magic == kCompensationMagic &&
        (frame.phase == Phase::OutputsDrained || frame.phase == Phase::LayoutDrained || desktop_confirmed);
    if (!unpack_desktop_execution(frame.desktop_execution, desktop) || desktop.recorded != desktop_result ||
        (frame.magic == kCompensationMagic && desktop_confirmed &&
            (!display_desktop_execution_allows_confirmation(desktop, frame.phase != Phase::OutputsConfirmed, error) || !previous ||
             std::memcmp(&frame.desktop_execution, &previous->desktop_execution, sizeof(frame.desktop_execution)))) ||
        ((frame.phase == Phase::OutputsDrained || frame.phase == Phase::OutputsConfirmed) && desktop.receipt_valid &&
         desktop.request.submission != DisplayLayoutRestoreSubmission::NotSubmitted &&
          desktop.request.submission != DisplayLayoutRestoreSubmission::AlreadyRestored &&
          !(frame.phase == Phase::OutputsDrained && desktop.request.submission == DisplayLayoutRestoreSubmission::WorkerNeverStarted)))
        return fail(error, "output/layout request evidence is missing, changed or incompatible with its phase");
    DisplayUninstallTopology original_desktop;
    if (!decode_display_uninstall_topology(original.restore_baseline.topology, original_desktop, error) ||
        original_desktop.desktop.owner_sid != frame.authorization.actor_sid)
        return fail(error, "compensation decision must belong to the original desktop owner");
    DisplayDriverCompensationObservation observed;
    DisplayDriverCompensationAssessment assessment;
    if (!decode_observation(frame, observed, error) || !eligible(original, observed, assessment, error)) return false;
    const uint32_t original_running = running_mask(original.restore_baseline.adapters);
    const uint32_t current_running = running_mask(observed.runtime);
    if (frame.adapter_mask & ~original_running)
        return fail(error, "compensation cannot start an originally stopped adapter");
    const bool is_adapter = adapter_phase(frame.phase);
    if ((is_adapter && (frame.adapter_index >= observed.runtime.size() ||
            !(frame.adapter_mask & (uint32_t(1) << frame.adapter_index)))) ||
        (!is_adapter && frame.adapter_index != UINT32_MAX))
        return fail(error, "compensation action names an adapter outside its original plan");
    if (!previous) {
        if (frame.phase != Phase::Authorized || frame.adapter_mask != (original_running & ~current_running))
            return fail(error, "initial compensation plan does not match the authorized observation");
        confirmed = 0;
        return true;
    }
    if (frame.adapter_mask != previous->adapter_mask ||
        std::memcmp(&frame.authorization, &previous->authorization, sizeof(frame.authorization)))
        return fail(error, "compensation authorization or adapter plan changed");
    const uint32_t remaining = frame.adapter_mask & ~confirmed;
    uint32_t next_index = 0;
    while (next_index < 16 && !(remaining & (uint32_t(1) << next_index))) ++next_index;
    const auto before = previous->phase, after = frame.phase;
    const bool next_action = before == Phase::Authorized || before == Phase::AdapterConfirmed;
    const bool transition =
        (next_action && remaining && after == Phase::AdapterIntent && frame.adapter_index == next_index) ||
        (before == Phase::AdapterDrained && after == Phase::AdapterIntent &&
            previous->execution.recorded && previous->execution.receipt_valid &&
            previous->execution.submission == static_cast<UINT>(DisplayAdapterRestoreSubmission::WorkerNeverStarted) &&
            frame.adapter_index == previous->adapter_index && frame.adapter_index == next_index) ||
        (next_action && !remaining && after == Phase::OutputsIntent) ||
        (before == Phase::AdapterIntent && after == Phase::AdapterDrained && frame.adapter_index == previous->adapter_index) ||
        (before == Phase::AdapterDrained && after == Phase::AdapterConfirmed && frame.adapter_index == previous->adapter_index) ||
        (before == Phase::OutputsIntent && after == Phase::OutputsDrained) ||
        (before == Phase::OutputsDrained && after == Phase::OutputsConfirmed) ||
        (before == Phase::OutputsDrained && after == Phase::OutputsIntent &&
            previous->desktop_execution.recorded && previous->desktop_execution.receipt_valid &&
            (previous->desktop_execution.submission == static_cast<UINT>(DisplayLayoutRestoreSubmission::NotSubmitted) ||
             previous->desktop_execution.submission == static_cast<UINT>(DisplayLayoutRestoreSubmission::WorkerNeverStarted)) &&
            !previous->desktop_execution.system_error) ||
        (before == Phase::OutputsConfirmed && after == Phase::LayoutIntent) ||
        (before == Phase::LayoutDrained && after == Phase::LayoutIntent &&
            previous->desktop_execution.recorded && previous->desktop_execution.receipt_valid &&
            previous->desktop_execution.submission == static_cast<UINT>(DisplayLayoutRestoreSubmission::WorkerNeverStarted) &&
            !previous->desktop_execution.system_error) ||
        (before == Phase::LayoutIntent && after == Phase::LayoutDrained) ||
        (before == Phase::LayoutDrained && after == Phase::LayoutConfirmed) ||
        (before == Phase::LayoutConfirmed && after == Phase::RollbackVerified);
    if (!transition) return fail(error, "compensation cannot skip, replay or reorder an action");
    uint32_t required_running = (original_running & ~frame.adapter_mask) | confirmed;
    uint32_t allowed_running = required_running;
    if (after == Phase::AdapterDrained || after == Phase::AdapterConfirmed) {
        allowed_running |= uint32_t(1) << frame.adapter_index;
        if (after == Phase::AdapterConfirmed) required_running = allowed_running;
    }
    if ((current_running & required_running) != required_running || (current_running & ~allowed_running))
        return fail(error, "compensation runtime evidence changed outside the current action or lacks its effect");
    DisplayDriverCompensationObservation prior;
    DisplayDriverCompensationAssessment prior_assessment;
    if (!decode_observation(*previous, prior, error) || !eligible(original, prior, prior_assessment, error)) return false;
    const auto& current_ids = observed.inventory.monitor_instances;
    const auto& prior_ids = prior.inventory.monitor_instances;
    const auto& missing = assessment.desktop.missing_original_virtual_outputs;
    const auto& prior_missing = prior_assessment.desktop.missing_original_virtual_outputs;
    if (!std::includes(current_ids.begin(), current_ids.end(), prior_ids.begin(), prior_ids.end()) ||
        !std::includes(prior_missing.begin(), prior_missing.end(), missing.begin(), missing.end()))
        return fail(error, "an already observed original output disappeared during compensation");
    if (after >= Phase::OutputsConfirmed &&
        !same_virtual_display_inventory(observed.inventory, original.baseline))
        return fail(error, "output confirmation requires the complete original device inventory");
    if (after >= Phase::LayoutConfirmed &&
        assessment.desktop.classification != DisplayUninstallDesktopCheck::MatchesOriginal)
        return fail(error, "rollback confirmation requires the complete original desktop and modes");
    if (after == Phase::AdapterConfirmed) confirmed |= uint32_t(1) << frame.adapter_index;
    return true;
}
bool read_compensation(HANDLE file, HANDLE lifecycle, CompensationFrame& last, uint32_t& confirmed,
    Frame& source, DisplayDriverLifecycleState& original, std::string* error,
    const std::wstring& expected_path = display_driver_compensation_pending_path(),
    const std::wstring& expected_source = display_driver_lifecycle_pending_path()) {
    confirmed = 0;
    if (!identity_matches(file, expected_path, error) ||
        !source_state(lifecycle, source, original, error, expected_source)) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{}, start{};
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileInformationByHandle(file, &info) ||
        info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT) ||
        info.nNumberOfLinks != 1 || !GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
        size.QuadPart > static_cast<LONGLONG>(kMaxFrames * sizeof(CompensationFrame)) ||
        !SetFilePointerEx(file, start, nullptr, FILE_BEGIN))
        return fail(error, "compensation journal is not a complete bounded regular file");
    UINT header[2]{}; DWORD header_read = 0;
    if (!ReadFile(file, header, sizeof(header), &header_read, nullptr) || header_read != sizeof(header))
        return fail(error, "compensation journal header is incomplete");
    const bool legacy = header[0] == kCompensationMagicV1;
    const bool v2 = header[0] == kCompensationMagicV2;
    const auto frame_bytes = legacy ? sizeof(CompensationFrameV1) : v2 ? sizeof(CompensationFrameV2) : sizeof(CompensationFrame);
    if ((!legacy && !v2 && header[0] != kCompensationMagic) || header[1] != frame_bytes || size.QuadPart % frame_bytes ||
        size.QuadPart / frame_bytes > kMaxFrames || !SetFilePointerEx(file, start, nullptr, FILE_BEGIN))
        return fail(error, "compensation journal version or frame size is invalid");
    const auto count = static_cast<uint64_t>(size.QuadPart / frame_bytes);
    for (uint64_t i = 0; i < count; ++i) {
        auto frame_storage = std::make_unique<CompensationFrame>();
        auto& frame = *frame_storage;
        DWORD read = 0;
        if (legacy) {
            auto old_storage = std::make_unique<CompensationFrameV1>();
            auto& old = *old_storage;
            if (!ReadFile(file, &old, sizeof(old), &read, nullptr) || read != sizeof(old)) return false;
            std::memcpy(&frame, &old, offsetof(CompensationFrameV1, checksum));
            frame.checksum = old.checksum;
        } else if (v2) {
            auto old_storage = std::make_unique<CompensationFrameV2>();
            auto& old = *old_storage;
            if (!ReadFile(file, &old, sizeof(old), &read, nullptr) || read != sizeof(old)) return false;
            std::memcpy(&frame, &old, offsetof(CompensationFrameV2, checksum)); frame.checksum = old.checksum;
        } else if (!ReadFile(file, &frame, sizeof(frame), &read, nullptr) || read != sizeof(frame)) return false;
        if (!validate_frame(frame, i ? &last : nullptr, source, original, confirmed, error)) return false;
        last = frame;
    }
    return true;
}
bool write_compensation(HANDLE file, const CompensationFrame& frame, std::string* error) {
    LARGE_INTEGER end{};
    DWORD written = 0;
    const void* data = &frame; DWORD bytes = sizeof(frame);
    std::unique_ptr<CompensationFrameV2> old_storage;
    if (frame.magic == kCompensationMagicV2) {
        old_storage = std::make_unique<CompensationFrameV2>();
        auto& old = *old_storage;
        std::memcpy(&old, &frame, offsetof(CompensationFrameV2, checksum)); old.checksum = frame.checksum;
        data = old_storage.get(); bytes = sizeof(old);
    }
    return (SetFilePointerEx(file, end, nullptr, FILE_END) &&
        WriteFile(file, data, bytes, &written, nullptr) && written == bytes &&
        FlushFileBuffers(file)) ||
        fail(error, "compensation journal write or flush failed; retain the pending record and do not launch an action");
}
bool administrator(std::string* error) {
    return process_is_elevated_administrator() || fail(error, "an elevated administrator must authorize compensation records");
}
bool original_actor(const CompensationFrame& frame, std::string* error) {
    DisplayDriverLifecycleAcknowledgment actor;
    return (make_ack(actor, error) && actor.actor_sid == frame.authorization.actor_sid) ||
        fail(error, "compensation continuation belongs to a different administrator");
}
bool context_matches(const DisplayDriverLifecycleState& original,
    const DisplayUninstallDesktopContext& current, std::string* error) {
    DisplayUninstallTopology desktop;
    if (!decode_display_uninstall_topology(original.restore_baseline.topology, desktop, error)) return false;
    if (!desktop.desktop.has_boot_id || !current.has_boot_id)
        return fail(error, "compensation requires original and current boot evidence; legacy snapshots cannot be upgraded by observation");
    return desktop.desktop == current ||
        fail(error, "current boot, user, session or login differs from the original uninstall");
}
bool current_context_matches(const DisplayDriverLifecycleState& original, std::string* error) {
    DisplayUninstallDesktopContext current;
    return read_display_uninstall_context(current, error) && context_matches(original, current, error);
}
} // namespace compensation_detail

HANDLE authorize_display_driver_compensation_store(HANDLE lifecycle, const std::string& requested_operation_id,
    const DisplayDriverCompensationObservation& observed, std::string* error) {
    using namespace compensation_detail;
    if (error) error->clear();
    if (!administrator(error) || !hex_id(requested_operation_id)) {
        fail(error, "compensation requires an elevated administrator and an explicit uninstall operation ID");
        return INVALID_HANDLE_VALUE;
    }
    const auto path = display_driver_compensation_pending_path();
    LifecycleTransactionGate gate;
    if (!gate.acquire(std::filesystem::path(path).parent_path().wstring(), error) ||
        !display_driver_compensation_disk_idle(error) || !display_driver_command_disk_idle(error)) return INVALID_HANDLE_VALUE;
    DisplayUninstallDesktopContext before;
    if (!read_display_uninstall_context(before, error)) return INVALID_HANDLE_VALUE;
    auto source_storage = std::make_unique<Frame>();
    auto& source = *source_storage;
    DisplayDriverLifecycleState original;
    auto initial_storage = std::make_unique<CompensationFrame>();
    auto& initial = *initial_storage;
    DisplayDriverLifecycleAcknowledgment decision;
    DisplayDriverCompensationAssessment assessment;
    if (!source_state(lifecycle, source, original, error) || !context_matches(original, before, error)) return INVALID_HANDLE_VALUE;
    if (original.operation_id != requested_operation_id) {
        fail(error, "the requested compensation operation does not match the pending uninstall");
        return INVALID_HANDLE_VALUE;
    }
    if (!eligible(original, observed, assessment, error) || !make_ack(decision, error) ||
        !pack_audit(decision, initial.authorization) || !encode_observation(observed, initial, error))
        return INVALID_HANDLE_VALUE;
    initial.sequence = 1;
    initial.lifecycle_checksum = source.checksum;
    copy(initial.operation_id, sizeof(initial.operation_id), requested_operation_id);
    initial.adapter_mask = running_mask(original.restore_baseline.adapters) & ~running_mask(observed.runtime);
    initial.checksum = checksum(initial);
    uint32_t confirmed = 0;
    if (!validate_frame(initial, nullptr, source, original, confirmed, error) ||
        !current_context_matches(original, error)) return INVALID_HANDLE_VALUE;
    std::wstring staged;
    HANDLE file = create_staged_machine_state_file(path, staged, error);
    if (file == INVALID_HANDLE_VALUE) return file;
    if (!write_compensation(file, initial, error) ||
        !publish_staged_machine_state_file(file, staged, path, error)) {
        discard_staged_machine_state_file(file, staged);
        CloseHandle(file); return INVALID_HANDLE_VALUE;
    }
    return file;
}
HANDLE open_display_driver_compensation_store(HANDLE lifecycle, const std::string& operation_id, std::string* error) {
    using namespace compensation_detail;
    if (error) error->clear();
    if (!administrator(error) || !hex_id(operation_id) || !display_driver_finalization_disk_idle(error)) return INVALID_HANDLE_VALUE;
    const auto path = display_driver_compensation_pending_path();
    LifecycleTransactionGate gate;
    if (!gate.acquire(std::filesystem::path(path).parent_path().wstring(), error, true) ||
        !display_driver_finalization_disk_idle(error) || !display_driver_command_disk_idle(error)) return INVALID_HANDLE_VALUE;
    DisplayUninstallDesktopContext before;
    if (!read_display_uninstall_context(before, error)) return INVALID_HANDLE_VALUE;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        fail(error, "compensation journal is absent, inaccessible or still owned by another writer");
        return file;
    }
    auto frame_storage = std::make_unique<CompensationFrame>();
    auto& frame = *frame_storage;
    auto source_storage = std::make_unique<Frame>();
    auto& source = *source_storage;
    DisplayDriverLifecycleState original;
    uint32_t confirmed = 0;
    if (!read_compensation(file, lifecycle, frame, confirmed, source, original, error) ||
        !context_matches(original, before, error) || !original_actor(frame, error) ||
        !current_context_matches(original, error)) {
        CloseHandle(file); return INVALID_HANDLE_VALUE;
    }
    if (original.operation_id != operation_id) {
        fail(error, "the requested compensation operation does not match its journal");
        CloseHandle(file); return INVALID_HANDLE_VALUE;
    }
    return file;
}
bool load_display_driver_compensation_store(HANDLE file, HANDLE lifecycle,
    DisplayDriverCompensationState& out, std::string* error) {
    using namespace compensation_detail;
    out = {};
    if (error) error->clear();
    auto frame_storage = std::make_unique<CompensationFrame>();
    auto& frame = *frame_storage;
    auto source_storage = std::make_unique<Frame>();
    auto& source = *source_storage;
    DisplayDriverLifecycleState original;
    uint32_t confirmed = 0;
    if (!read_compensation(file, lifecycle, frame, confirmed, source, original, error)) return false;
    DisplayDriverCompensationState result;
    result.journal_version = frame.magic == kCompensationMagicV1 ? 1 : frame.magic == kCompensationMagicV2 ? 2 : 3;
    result.operation_id = frame.operation_id;
    unpack_audit(frame.authorization, result.authorization, nullptr);
    result.phase = frame.phase; result.sequence = frame.sequence;
    result.adapter_mask = frame.adapter_mask; result.adapter_index = frame.adapter_index;
    if (!decode_observation(frame, result.observation, error) || !unpack_execution(frame.execution, result.execution) ||
        !unpack_desktop_execution(frame.desktop_execution, result.desktop_execution)) return false;
    out = std::move(result);
    return true;
}
bool append_display_driver_compensation_store(HANDLE file, HANDLE lifecycle,
    DisplayDriverCompensationPhase phase, uint32_t adapter_index,
    const DisplayDriverCompensationObservation& observed, std::string* error, const DisplayAdapterExecutionResult* execution,
    const DisplayDesktopExecutionResult* desktop_execution) {
    using namespace compensation_detail;
    if (error) error->clear();
    if (!administrator(error) || !display_driver_finalization_disk_idle(error)) return false;
    LifecycleTransactionGate gate;
    if (!gate.acquire(std::filesystem::path(display_driver_compensation_pending_path()).parent_path().wstring(), error, true) ||
        !display_driver_finalization_disk_idle(error) || !display_driver_command_disk_idle(error)) return false;
    DisplayUninstallDesktopContext before;
    if (!read_display_uninstall_context(before, error)) return false;
    auto last_storage = std::make_unique<CompensationFrame>();
    auto& last = *last_storage;
    auto source_storage = std::make_unique<Frame>();
    auto& source = *source_storage;
    DisplayDriverLifecycleState original;
    uint32_t confirmed = 0;
    if (!read_compensation(file, lifecycle, last, confirmed, source, original, error) ||
        !context_matches(original, before, error) || !original_actor(last, error)) return false;
    if (last.magic != kCompensationMagic && (last.magic != kCompensationMagicV2 || !adapter_phase(phase)))
        return fail(error, "legacy compensation is observation-only; missing request evidence cannot be upgraded");
    auto next_storage = std::make_unique<CompensationFrame>(last);
    auto& next = *next_storage;
    next.sequence = last.sequence + 1; next.previous_checksum = last.checksum;
    next.phase = phase; next.adapter_index = adapter_index;
    if (phase == Phase::AdapterDrained) {
        if (!execution || !execution->recorded || !pack_execution(*execution, next.execution))
            return fail(error, "adapter drain must carry explicit supervised execution evidence");
    } else {
        if (execution) return fail(error, "request evidence can only be published with its adapter drain");
        if (phase != Phase::AdapterConfirmed) next.execution = {};
    }
    if (phase == Phase::OutputsDrained || phase == Phase::LayoutDrained) {
        if (!desktop_execution || !desktop_execution->recorded || !pack_desktop_execution(*desktop_execution, next.desktop_execution))
            return fail(error, "output/layout drain must carry explicit supervised execution evidence");
    } else {
        if (desktop_execution) return fail(error, "desktop request evidence can only be published with its drain");
        if (phase != Phase::OutputsConfirmed && phase != Phase::LayoutConfirmed && phase != Phase::RollbackVerified)
            next.desktop_execution = {};
    }
    if (!encode_observation(observed, next, error)) return false;
    next.checksum = frame_checksum(next);
    return validate_frame(next, &last, source, original, confirmed, error) &&
        current_context_matches(original, error) && write_compensation(file, next, error);
}
namespace compensation_finalization_detail {
constexpr UINT kFinalizationMagic = 0x43434631; // CCF1: immutable joint rollback decision.
struct FileEvidence {
    DWORD volume = 0, index_high = 0, index_low = 0, reserved = 0;
    uint64_t bytes = 0, last_checksum = 0;
};
struct Receipt {
    UINT magic = kFinalizationMagic, bytes = sizeof(Receipt), outcome = 1, reserved = 0; // 1 = original state verified restored.
    FileEvidence lifecycle{}, compensation{};
    char operation[33]{}, decision[33]{}, actor[256]{}, authorized_at[32]{}, verified_at[32]{};
    BYTE reserved_tail[6]{};
    uint64_t checksum = 0;
};
static_assert(offsetof(Receipt, checksum) == 472);
std::wstring archive_path(const std::wstring& pending, const std::string& operation) {
    return pending + L".rollback-" + std::wstring(operation.begin(), operation.end());
}
bool absent(const std::wstring& path) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    const auto code = GetLastError();
    return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
}
bool file_evidence(HANDLE file, uint64_t last_checksum, FileEvidence& out, std::string* error) {
    BY_HANDLE_FILE_INFORMATION info{}; LARGE_INTEGER size{};
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileInformationByHandle(file, &info) ||
        info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT) || info.nNumberOfLinks != 1 ||
        !GetFileSizeEx(file, &size) || size.QuadPart <= 0 || !file_and_parent_trusted(file, error))
        return fail(error, "joint finalization requires trusted single-link regular journal files");
    out = {info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow, 0, static_cast<uint64_t>(size.QuadPart), last_checksum};
    return true;
}
bool same_file(const FileEvidence& a, const FileEvidence& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }
bool receipt_valid(const Receipt& receipt, const std::string& operation, std::string* error) {
    if (receipt.magic != kFinalizationMagic || receipt.bytes != sizeof(receipt) || receipt.outcome != 1 || receipt.reserved ||
        receipt.checksum != checksum(receipt) || receipt.operation[32] || receipt.decision[32] ||
        !std::memchr(receipt.actor, 0, sizeof(receipt.actor)) || !std::memchr(receipt.authorized_at, 0, sizeof(receipt.authorized_at)) ||
        !std::memchr(receipt.verified_at, 0, sizeof(receipt.verified_at)) || receipt.operation != operation ||
        !hex_id(receipt.operation) || !hex_id(receipt.decision) || !std::string(receipt.actor).starts_with("S-") ||
        !valid_timestamp(receipt.authorized_at) || !valid_timestamp(receipt.verified_at) ||
        receipt.lifecycle.reserved || receipt.compensation.reserved || !receipt.lifecycle.bytes || !receipt.compensation.bytes)
        return fail(error, "joint rollback receipt is incomplete, corrupt or bound to another operation");
    Receipt canonical{};
    canonical.lifecycle = receipt.lifecycle; canonical.compensation = receipt.compensation;
    copy(canonical.operation, sizeof(canonical.operation), receipt.operation);
    copy(canonical.decision, sizeof(canonical.decision), receipt.decision);
    copy(canonical.actor, sizeof(canonical.actor), receipt.actor);
    copy(canonical.authorized_at, sizeof(canonical.authorized_at), receipt.authorized_at);
    copy(canonical.verified_at, sizeof(canonical.verified_at), receipt.verified_at);
    canonical.checksum = checksum(canonical);
    return !std::memcmp(&canonical, &receipt, sizeof(receipt)) || fail(error, "joint receipt contains noncanonical unused bytes");
}
bool receipt_actor(const Receipt& receipt, std::string* error) {
    DisplayDriverLifecycleAcknowledgment current;
    return (compensation_detail::administrator(error) && make_ack(current, error) && current.actor_sid == receipt.actor) ||
        fail(error, "only the original elevated actor may complete recorded rollback metadata");
}
bool read_receipt(HANDLE file, const std::wstring& path, const std::string& operation, Receipt& receipt, std::string* error) {
    LARGE_INTEGER size{}, start{}; DWORD read = 0; FileEvidence identity;
    return (identity_matches(file, path, error) && file_evidence(file, 0, identity, error) && GetFileSizeEx(file, &size) &&
        size.QuadPart == sizeof(receipt) && SetFilePointerEx(file, start, nullptr, FILE_BEGIN) &&
        ReadFile(file, &receipt, sizeof(receipt), &read, nullptr) && read == sizeof(receipt) && receipt_valid(receipt, operation, error)) ||
        fail(error, "cannot read an exact trusted rollback finalization receipt; preserve all evidence");
}
void publish_result(const Receipt& receipt, bool retired, DisplayDriverCompensationFinalization& result) {
    result.operation_id = receipt.operation;
    result.authorization = {receipt.decision, receipt.actor, receipt.authorized_at};
    result.verified_at = receipt.verified_at; result.retired = retired;
}
bool verify_journals(HANDLE lifecycle, HANDLE compensation, const std::wstring& lifecycle_path, const std::wstring& compensation_path,
    const Receipt& receipt, std::string* error) {
    auto last_storage = std::make_unique<compensation_detail::CompensationFrame>();
    auto& last = *last_storage;
    auto source_storage = std::make_unique<Frame>();
    auto& source = *source_storage;
    DisplayDriverLifecycleState original; uint32_t confirmed = 0;
    if (!compensation_detail::read_compensation(compensation, lifecycle, last, confirmed, source, original, error, compensation_path, lifecycle_path) ||
        last.magic != compensation_detail::kCompensationMagic || last.phase != DisplayDriverCompensationPhase::RollbackVerified ||
        original.operation_id != receipt.operation || std::string(last.authorization.decision_id) != receipt.decision ||
        std::string(last.authorization.actor_sid) != receipt.actor || std::string(last.authorization.acknowledged_at) != receipt.authorized_at)
        return fail(error, "finalization requires both original journal chains and the same verified rollback decision");
    FileEvidence current_source, current_compensation;
    return (file_evidence(lifecycle, source.checksum, current_source, error) &&
        file_evidence(compensation, last.checksum, current_compensation, error) &&
        same_file(current_source, receipt.lifecycle) && same_file(current_compensation, receipt.compensation)) ||
        fail(error, "finalization journal identity, size or terminal checksum changed");
}
bool archive_file(HANDLE file, const std::wstring& from, const std::wstring& destination, std::string* error) {
    if (!identity_matches(file, from, error) || !absent(destination))
        return fail(error, "rollback archive already exists or source identity changed; never replace an archive");
    std::vector<BYTE> storage(sizeof(FILE_RENAME_INFO) + (destination.size() + 1) * sizeof(wchar_t));
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    rename->ReplaceIfExists = FALSE;
    rename->FileNameLength = static_cast<DWORD>(destination.size() * sizeof(wchar_t));
    std::copy(destination.c_str(), destination.c_str() + destination.size() + 1, rename->FileName);
    return (FlushFileBuffers(file) && SetFileInformationByHandle(file, FileRenameInfo, rename, static_cast<DWORD>(storage.size())) &&
        identity_matches(file, destination, error) && FlushFileBuffers(file)) ||
        fail(error, "rollback archive rename or flush failed; resume the same recorded metadata decision");
}
bool archive_remaining(HANDLE marker, HANDLE lifecycle, HANDLE compensation, bool source_archived, bool compensation_archived,
    const Receipt& receipt, DisplayDriverCompensationFinalization& result, std::string* error) {
    const std::string operation = receipt.operation;
    const auto source_pending = display_driver_lifecycle_pending_path(), comp_pending = display_driver_compensation_pending_path();
    const auto source_archive = archive_path(source_pending, operation), comp_archive = archive_path(comp_pending, operation);
    const auto receipt_pending = display_driver_finalization_pending_path(), receipt_archive = archive_path(receipt_pending, operation);
    auto source_path = source_archived ? source_archive : source_pending;
    auto comp_path = compensation_archived ? comp_archive : comp_pending;
    if (!verify_journals(lifecycle, compensation, source_path, comp_path, receipt, error) ||
        !display_driver_command_disk_idle(error) || !FlushFileBuffers(marker))
        return fail(error, "cannot establish durable finalization before archival");
    if (!source_archived) {
        if (!archive_file(lifecycle, source_path, source_archive, error)) return false;
        source_path = source_archive;
    }
    if (!verify_journals(lifecycle, compensation, source_path, comp_path, receipt, error)) return false;
    if (!compensation_archived) {
        if (!archive_file(compensation, comp_path, comp_archive, error)) return false;
        comp_path = comp_archive;
    }
    if (!verify_journals(lifecycle, compensation, source_path, comp_path, receipt, error) ||
        !absent(source_pending) || !absent(comp_pending) || !display_driver_command_disk_idle(error) ||
        !archive_file(marker, receipt_pending, receipt_archive, error)) return false;
    publish_result(receipt, true, result);
    return true;
}
bool select_journal(const std::wstring& pending, const std::wstring& archive, bool completed,
    LifecycleHandle& handle, bool& archived, std::string* error) {
    const bool no_pending = absent(pending), no_archive = absent(archive);
    if (completed) {
        if (no_archive) return fail(error, "completed rollback is missing its original archived evidence");
        archived = true;
    } else {
        if (no_pending == no_archive) return fail(error, "rollback has missing or ambiguous journal locations; preserve both paths");
        archived = no_pending;
    }
    const auto& path = archived ? archive : pending;
    handle.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
    return (handle.value != INVALID_HANDLE_VALUE && identity_matches(handle.value, path, error)) ||
        fail(error, "cannot exclusively reopen original rollback evidence");
}
} // namespace compensation_finalization_detail

bool finalize_display_driver_compensation_store(HANDLE file, HANDLE lifecycle,
    DisplayDriverCompensationFinalization& result, std::string* error) {
    using namespace compensation_finalization_detail;
    result = {}; if (error) error->clear();
    if (!compensation_detail::administrator(error)) return false;
    LifecycleTransactionGate gate;
    const auto pending = display_driver_finalization_pending_path();
    if (!gate.acquire(std::filesystem::path(pending).parent_path().wstring(), error, true) ||
        !display_driver_finalization_disk_idle(error) || !display_driver_command_disk_idle(error)) return false;
    auto last_storage = std::make_unique<compensation_detail::CompensationFrame>();
    auto& last = *last_storage;
    auto source_storage = std::make_unique<Frame>();
    auto& source = *source_storage;
    DisplayDriverLifecycleState original; uint32_t confirmed = 0;
    if (!compensation_detail::read_compensation(file, lifecycle, last, confirmed, source, original, error) ||
        last.magic != compensation_detail::kCompensationMagic || last.phase != DisplayDriverCompensationPhase::RollbackVerified ||
        !compensation_detail::original_actor(last, error) || !compensation_detail::current_context_matches(original, error))
        return fail(error, "joint rollback finalization requires the original actor/context and CDC3 RollbackVerified");
    const auto operation = original.operation_id;
    if (!absent(archive_path(pending, operation)) || !absent(archive_path(display_driver_lifecycle_pending_path(), operation)) ||
        !absent(archive_path(display_driver_compensation_pending_path(), operation)))
        return fail(error, "this operation already has archive evidence; do not replace it or create another final decision");
    Receipt receipt{};
    copy(receipt.operation, sizeof(receipt.operation), operation);
    copy(receipt.decision, sizeof(receipt.decision), last.authorization.decision_id);
    copy(receipt.actor, sizeof(receipt.actor), last.authorization.actor_sid);
    copy(receipt.authorized_at, sizeof(receipt.authorized_at), last.authorization.acknowledged_at);
    if (!copy(receipt.verified_at, sizeof(receipt.verified_at), virtual_display_timestamp_utc()) ||
        !file_evidence(lifecycle, source.checksum, receipt.lifecycle, error) || !file_evidence(file, last.checksum, receipt.compensation, error)) return false;
    receipt.checksum = checksum(receipt);
    if (!receipt_valid(receipt, operation, error) || !compensation_detail::current_context_matches(original, error)) return false;
    LifecycleHandle marker;
    std::wstring staged;
    marker.value = create_staged_machine_state_file(pending, staged, error);
    if (marker.value == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    if (!WriteFile(marker.value, &receipt, sizeof(receipt), &written, nullptr) ||
        written != sizeof(receipt) || !FlushFileBuffers(marker.value)) {
        discard_staged_machine_state_file(marker.value, staged);
        return fail(error, "cannot durably publish rollback finalization; preserve the marker and both original journals");
    }
    Receipt verified;
    if (!read_receipt(marker.value, staged, operation, verified, error) || !verify_journals(lifecycle, file,
        display_driver_lifecycle_pending_path(), display_driver_compensation_pending_path(), verified, error) ||
        !publish_staged_machine_state_file(marker.value, staged, pending, error)) {
        discard_staged_machine_state_file(marker.value, staged);
        return false;
    }
    publish_result(verified, false, result);
    return archive_remaining(marker.value, lifecycle, file, false, false, verified, result, error);
}
bool resume_display_driver_compensation_finalization(const std::string& operation,
    DisplayDriverCompensationFinalization& result, std::string* error) {
    using namespace compensation_finalization_detail;
    result = {}; if (error) error->clear();
    if (!hex_id(operation) || !compensation_detail::administrator(error))
        return fail(error, "finalization recovery requires an explicit operation ID and elevated actor");
    const auto pending = display_driver_finalization_pending_path(), archived = archive_path(pending, operation);
    LifecycleTransactionGate gate;
    if (!gate.acquire(std::filesystem::path(pending).parent_path().wstring(), error, true)) return false;
    const bool completed = absent(pending);
    if (completed ? absent(archived) : !absent(archived))
        return fail(error, "finalization decision is absent or ambiguous; cannot infer one from current device state");
    LifecycleHandle marker;
    const auto& marker_path = completed ? archived : pending;
    marker.value = CreateFileW(marker_path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
    Receipt receipt{};
    if (marker.value == INVALID_HANDLE_VALUE || !read_receipt(marker.value, marker_path, operation, receipt, error) ||
        !receipt_actor(receipt, error)) return false;
    LifecycleHandle lifecycle, compensation;
    bool source_archived = false, comp_archived = false;
    const auto source_pending = display_driver_lifecycle_pending_path(), comp_pending = display_driver_compensation_pending_path();
    const auto source_archive = archive_path(source_pending, operation), comp_archive = archive_path(comp_pending, operation);
    if (!select_journal(source_pending, source_archive, completed, lifecycle, source_archived, error) ||
        !select_journal(comp_pending, comp_archive, completed, compensation, comp_archived, error) ||
        !verify_journals(lifecycle.value, compensation.value, source_archived ? source_archive : source_pending,
            comp_archived ? comp_archive : comp_pending, receipt, error)) return false;
    publish_result(receipt, completed, result);
    if (completed) {
        // A previous final rename may have succeeded before a reported flush
        // failure. Retry durability only on these original archived objects.
        if (!FlushFileBuffers(lifecycle.value) || !FlushFileBuffers(compensation.value) || !FlushFileBuffers(marker.value)) {
            result.retired = false;
            return fail(error, "cannot flush the recorded archives; retry metadata completion without changing devices");
        }
        return true; // A historical result never touches a newer live transaction.
    }
    return archive_remaining(marker.value, lifecycle.value, compensation.value, source_archived, comp_archived, receipt, result, error);
}
namespace compensation_binding_detail {
using FileEvidence = compensation_finalization_detail::FileEvidence;
struct Record {
    UINT magic = 0x43444231, bytes = sizeof(Record), reference_bytes = 0, reserved = 0; // CDB1 observation binding.
    FileEvidence lifecycle{}, compensation{};
    uint64_t sequence = 0;
    char operation[33]{}, decision[33]{}, actor[256]{}, authorized_at[32]{};
    BYTE reference[440]{}, padding[6]{};
    uint64_t checksum = 0;
};
static_assert(sizeof(Record) == 896);
std::wstring path_for(const std::string& operation, const std::string& transaction) {
    if (!hex_id(operation) || !hex_id(transaction)) return {};
    return display_driver_compensation_pending_path() + L".reference-" + std::wstring(operation.begin(), operation.end()) +
        L"-" + std::wstring(transaction.begin(), transaction.end());
}
std::wstring recovery_path(DisplayRecoveryKind kind) {
    return kind == DisplayRecoveryKind::Topology ? display_topology_store_path() :
        kind == DisplayRecoveryKind::PersistentMode ? display_persistent_mode_store_path() : std::wstring();
}
bool source(HANDLE lifecycle, HANDLE compensation, const std::string& operation, const std::string& decision,
    compensation_detail::CompensationFrame& frame, Frame& original_frame, DisplayDriverLifecycleState& original, std::string* error) {
    uint32_t confirmed = 0;
    return (hex_id(operation) && hex_id(decision) && compensation_detail::administrator(error) &&
        display_driver_command_disk_idle(error) && display_driver_finalization_disk_idle(error) &&
        compensation_detail::read_compensation(compensation, lifecycle, frame, confirmed, original_frame, original, error) &&
        frame.magic == compensation_detail::kCompensationMagic && original.operation_id == operation && frame.authorization.decision_id == decision &&
        compensation_detail::original_actor(frame, error) && compensation_detail::current_context_matches(original, error)) ||
        fail(error, "desktop dependency binding requires the exact original CDC3 decision and current owner context");
}
bool decode(const Record& record, DisplayDriverRecoveryBinding& binding, std::string* error) {
    binding = {};
    if (record.magic != 0x43444231 || record.bytes != sizeof(record) || record.reference_bytes != sizeof(record.reference) ||
        record.reserved || record.checksum != checksum(record) || record.operation[32] || record.decision[32] ||
        !hex_id(record.operation) || !hex_id(record.decision) || !record.sequence || record.sequence > kMaxDisplayDriverCompensationFrames ||
        !std::memchr(record.actor, 0, sizeof(record.actor)) || !std::memchr(record.authorized_at, 0, sizeof(record.authorized_at)) ||
        !valid_timestamp(record.authorized_at) || record.lifecycle.reserved || record.compensation.reserved ||
        !record.lifecycle.bytes || record.compensation.bytes != record.sequence * sizeof(compensation_detail::CompensationFrame))
        return fail(error, "desktop dependency binding is incomplete or corrupt");
    DisplayDriverRecoveryBinding candidate;
    if (!decode_display_recovery_reference(std::vector<uint8_t>(std::begin(record.reference), std::end(record.reference)), candidate.recovery, error) ||
        candidate.recovery.identity.context.owner_sid != record.actor)
        return fail(error, "desktop reference belongs to a different recorded administrator");
    Record canonical;
    canonical.reference_bytes = record.reference_bytes; canonical.lifecycle = record.lifecycle; canonical.compensation = record.compensation;
    canonical.sequence = record.sequence;
    copy(canonical.operation, sizeof(canonical.operation), record.operation); copy(canonical.decision, sizeof(canonical.decision), record.decision);
    copy(canonical.actor, sizeof(canonical.actor), record.actor); copy(canonical.authorized_at, sizeof(canonical.authorized_at), record.authorized_at);
    std::copy(std::begin(record.reference), std::end(record.reference), std::begin(canonical.reference)); canonical.checksum = checksum(canonical);
    if (std::memcmp(&record, &canonical, sizeof(record))) return fail(error, "desktop binding contains noncanonical fields");
    candidate.operation_id = record.operation; candidate.authorization = {record.decision, record.actor, record.authorized_at};
    candidate.compensation_sequence = record.sequence; binding = std::move(candidate); return true;
}
bool read(HANDLE file, const std::wstring& path, Record& record, std::string* error) {
    LARGE_INTEGER size{}, start{}; DWORD read = 0;
    if (!identity_matches(file, path, error) || !GetFileSizeEx(file, &size) || size.QuadPart != sizeof(record) ||
        !SetFilePointerEx(file, start, nullptr, FILE_BEGIN) || !ReadFile(file, &record, sizeof(record), &read, nullptr) || read != sizeof(record))
        return fail(error, "cannot read the original protected desktop binding");
    return true;
}
bool verify(const Record& record, HANDLE lifecycle, HANDLE compensation, HANDLE recovery, DisplayRecoveryKind kind,
    const std::string& operation, const std::string& decision, const std::string& transaction, bool allow_progress,
    DisplayDriverRecoveryBinding& binding, std::string* error) {
    DisplayDriverRecoveryBinding candidate;
    auto frame_storage = std::make_unique<compensation_detail::CompensationFrame>();
    auto& frame = *frame_storage;
    auto original_frame_storage = std::make_unique<Frame>();
    auto& original_frame = *original_frame_storage;
    DisplayDriverLifecycleState original;
    if (!decode(record, candidate, error) || candidate.operation_id != operation || candidate.authorization.decision_id != decision ||
        candidate.recovery.identity.transaction_id != transaction || candidate.recovery.identity.kind != kind ||
        !source(lifecycle, compensation, operation, decision, frame, original_frame, original, error) || frame.sequence < record.sequence ||
        candidate.authorization.actor_sid != frame.authorization.actor_sid || candidate.authorization.acknowledged_at != frame.authorization.acknowledged_at ||
        !compensation_detail::context_matches(original, candidate.recovery.identity.context, error))
        return fail(error, "desktop binding no longer matches the original operation, decision and context");
    FileEvidence lifecycle_now, compensation_now;
    if (!compensation_finalization_detail::file_evidence(lifecycle, original_frame.checksum, lifecycle_now, error) ||
        !compensation_finalization_detail::file_evidence(compensation, frame.checksum, compensation_now, error) ||
        !compensation_finalization_detail::same_file(lifecycle_now, record.lifecycle) ||
        compensation_now.volume != record.compensation.volume || compensation_now.index_high != record.compensation.index_high ||
        compensation_now.index_low != record.compensation.index_low || compensation_now.bytes < record.compensation.bytes ||
        (!allow_progress && compensation_now.bytes != record.compensation.bytes))
        return fail(error, "desktop binding source journals were replaced, truncated or changed");
    LARGE_INTEGER position{}; position.QuadPart = static_cast<LONGLONG>(record.compensation.bytes - sizeof(frame));
    DWORD read = 0;
    auto bound_storage = std::make_unique<compensation_detail::CompensationFrame>();
    auto& bound = *bound_storage;
    if (!SetFilePointerEx(compensation, position, nullptr, FILE_BEGIN) || !ReadFile(compensation, &bound, sizeof(bound), &read, nullptr) ||
        read != sizeof(bound) || bound.sequence != record.sequence || bound.checksum != record.compensation.last_checksum ||
        !validate_display_recovery_reference(recovery, recovery_path(kind), candidate.recovery, allow_progress, error))
        return fail(error, "desktop binding original record prefix changed; no recovery action is authorized");
    if (!compensation_detail::current_context_matches(original, error)) return false;
    binding = std::move(candidate); return true;
}
} // namespace compensation_binding_detail

bool validate_display_driver_recovery_binding(HANDLE lifecycle, HANDLE compensation, HANDLE recovery,
    DisplayRecoveryKind kind, const std::string& operation, const std::string& decision, const std::string& transaction,
    bool allow_progress, DisplayDriverRecoveryBinding& binding, std::string* error) {
    binding = {}; if (error) error->clear();
    using namespace compensation_binding_detail;
    const auto path = path_for(operation, transaction);
    if (path.empty() || recovery_path(kind).empty() || !compensation_detail::administrator(error) ||
        !machine_state_directory_trusted(std::filesystem::path(path).parent_path().wstring(), error)) return false;
    LifecycleHandle file;
    file.value = CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    Record record;
    return file.value != INVALID_HANDLE_VALUE && read(file.value, path, record, error) &&
        verify(record, lifecycle, compensation, recovery, kind, operation, decision, transaction, allow_progress, binding, error);
}
bool bind_display_driver_recovery_reference(HANDLE lifecycle, HANDLE compensation, HANDLE recovery,
    DisplayRecoveryKind kind, const std::string& operation, const std::string& decision,
    DisplayDriverRecoveryBinding& binding, std::string* error) {
    binding = {}; if (error) error->clear();
    using namespace compensation_binding_detail;
    auto frame_storage = std::make_unique<compensation_detail::CompensationFrame>();
    auto& frame = *frame_storage;
    auto original_frame_storage = std::make_unique<Frame>();
    auto& original_frame = *original_frame_storage;
    DisplayDriverLifecycleState original;
    DisplayRecoveryReference reference;
    if (recovery_path(kind).empty() || !source(lifecycle, compensation, operation, decision, frame, original_frame, original, error) ||
        !capture_display_recovery_reference(recovery, recovery_path(kind), kind, reference, error) ||
        !compensation_detail::context_matches(original, reference.identity.context, error)) return false;
    const auto path = path_for(operation, reference.identity.transaction_id);
    LifecycleTransactionGate gate;
    if (path.empty() || !gate.acquire(std::filesystem::path(path).parent_path().wstring(), error, true)) return false;
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        return validate_display_driver_recovery_binding(lifecycle, compensation, recovery, kind, operation, decision,
            reference.identity.transaction_id, false, binding, error);
    const auto code = GetLastError();
    if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND) return fail(error, "cannot inspect the existing desktop binding");
    Record record;
    std::vector<uint8_t> encoded;
    if (!encode_display_recovery_reference(reference, encoded, error) || encoded.size() != sizeof(record.reference) ||
        !compensation_finalization_detail::file_evidence(lifecycle, original_frame.checksum, record.lifecycle, error) ||
        !compensation_finalization_detail::file_evidence(compensation, frame.checksum, record.compensation, error)) return false;
    record.reference_bytes = static_cast<UINT>(encoded.size()); record.sequence = frame.sequence;
    copy(record.operation, sizeof(record.operation), operation); copy(record.decision, sizeof(record.decision), decision);
    copy(record.actor, sizeof(record.actor), frame.authorization.actor_sid);
    copy(record.authorized_at, sizeof(record.authorized_at), frame.authorization.acknowledged_at);
    std::copy(encoded.begin(), encoded.end(), std::begin(record.reference)); record.checksum = checksum(record);
    DisplayDriverRecoveryBinding checked;
    if (!verify(record, lifecycle, compensation, recovery, kind, operation, decision, reference.identity.transaction_id, false, checked, error)) return false;
    LifecycleHandle file;
    std::wstring staged;
    file.value = create_staged_machine_state_file(path, staged, error);
    DWORD written = 0;
    if (file.value == INVALID_HANDLE_VALUE) return false;
    if (!WriteFile(file.value, &record, sizeof(record), &written, nullptr) ||
        written != sizeof(record) || !FlushFileBuffers(file.value) ||
        !publish_staged_machine_state_file(file.value, staged, path, error)) {
        discard_staged_machine_state_file(file.value, staged);
        return fail(error, "desktop binding publication failed; preserve any existing partial record");
    }
    if (!verify(record, lifecycle, compensation, recovery, kind, operation, decision, reference.identity.transaction_id, false, checked, error)) return false;
    binding = std::move(checked); return true;
}
} // namespace chast
