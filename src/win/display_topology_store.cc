#define NOMINMAX
#include "win/display_topology_store.h"

#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <algorithm>
#include <array>
#include <filesystem>
#include <limits>
#include <string_view>
#include <vector>

namespace chast {
namespace {
constexpr uint32_t kMagic = 0x31505443; // CTP1
constexpr uint32_t kVersion = 1;
constexpr uint32_t kMaxPayload = 2 * 1024 * 1024;
constexpr uint64_t kMaxFile = 128ull * 1024 * 1024;

#pragma pack(push, 1)
struct FrameHeader {
    uint32_t magic = kMagic;
    uint32_t version = kVersion;
    uint32_t kind = 0;
    uint32_t header_size = sizeof(FrameHeader);
    uint32_t payload_size = 0;
    uint32_t reserved = 0;
    uint64_t sequence = 0;
    uint64_t checksum = 0;
};
#pragma pack(pop)

bool fail(std::string* error, const char* message, DWORD code = 0) {
    if (error) {
        *error = message;
        if (code) *error += " (" + std::to_string(code) + ")";
    }
    return false;
}

bool current_user_sid(std::wstring& sid_text, PSID* sid_copy = nullptr) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD bytes = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    std::vector<uint8_t> token_user(bytes);
    const bool read = bytes && GetTokenInformation(token, TokenUser, token_user.data(), bytes, &bytes);
    CloseHandle(token);
    if (!read) return false;
    const auto* user = reinterpret_cast<const TOKEN_USER*>(token_user.data());
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &text)) return false;
    sid_text.assign(text);
    LocalFree(text);
    if (sid_copy) {
        const DWORD length = GetLengthSid(user->User.Sid);
        *sid_copy = LocalAlloc(LMEM_FIXED, length);
        if (!*sid_copy || !CopySid(length, *sid_copy, user->User.Sid)) {
            if (*sid_copy) LocalFree(*sid_copy);
            *sid_copy = nullptr;
            return false;
        }
    }
    return true;
}

PSECURITY_DESCRIPTOR security_descriptor(const std::wstring& sid) {
    const std::wstring sddl = L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;" + sid + L")";
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    return ConvertStringSecurityDescriptorToSecurityDescriptorW(
        sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr) ? descriptor : nullptr;
}

bool regular_object(HANDLE handle, bool directory, std::string* error) {
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof(tag)))
        return fail(error, "cannot inspect topology journal attributes", GetLastError());
    if (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        return fail(error, "topology journal path is a reparse point");
    if (((tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != directory)
        return fail(error, "topology journal path has the wrong object type");
    if (!directory) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info))
            return fail(error, "cannot inspect topology journal links", GetLastError());
        if (info.nNumberOfLinks != 1) return fail(error, "topology journal has unexpected hard links");
    }
    return true;
}

bool secure_object(HANDLE handle, bool directory, const std::wstring& sid,
                   std::string* error) {
    if (!regular_object(handle, directory, error)) return false;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR existing = nullptr;
    const DWORD read = GetSecurityInfo(handle, SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
        &owner, nullptr, &dacl, nullptr, &existing);
    if (read != ERROR_SUCCESS) return fail(error, "cannot inspect topology journal ACL", read);
    PSID expected = nullptr;
    std::wstring expected_text;
    const bool got_user_sid = current_user_sid(expected_text, &expected);
    std::array<uint8_t, SECURITY_MAX_SID_SIZE> admins_owner_storage{};
    DWORD admins_owner_size = static_cast<DWORD>(admins_owner_storage.size());
    const bool got_admin_sid = CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr,
        admins_owner_storage.data(), &admins_owner_size) != FALSE;
    const bool owned = got_user_sid && expected_text == sid && owner &&
        (EqualSid(owner, expected) || (got_admin_sid && EqualSid(owner, admins_owner_storage.data())));
    if (expected) LocalFree(expected);
    LocalFree(existing);
    if (!owned) return fail(error, "topology journal is not owned by the current user");

    PSECURITY_DESCRIPTOR desired = security_descriptor(sid);
    if (!desired) return fail(error, "cannot build topology journal ACL", GetLastError());
    BOOL present = FALSE, defaulted = FALSE;
    PACL desired_acl = nullptr;
    const bool parsed = GetSecurityDescriptorDacl(desired, &present, &desired_acl, &defaulted) && present;
    const DWORD set = parsed ? SetSecurityInfo(handle, SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
        nullptr, nullptr, desired_acl, nullptr) : ERROR_INVALID_ACL;
    LocalFree(desired);
    if (set != ERROR_SUCCESS) return fail(error, "cannot secure topology journal ACL", set);

    owner = nullptr; dacl = nullptr; existing = nullptr;
    const DWORD verify = GetSecurityInfo(handle, SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
        &owner, nullptr, &dacl, nullptr, &existing);
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision = 0;
    const bool protected_dacl = verify == ERROR_SUCCESS && existing &&
        GetSecurityDescriptorControl(existing, &control, &revision) &&
        (control & SE_DACL_PROTECTED) != 0;
    std::array<uint8_t, SECURITY_MAX_SID_SIZE> admins_verify_storage{};
    DWORD admins_verify_size = static_cast<DWORD>(admins_verify_storage.size());
    const bool got_admin_verify = CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr,
        admins_verify_storage.data(), &admins_verify_size) != FALSE;
    const bool verified_owner = verify == ERROR_SUCCESS && owner &&
        (expected = nullptr, current_user_sid(expected_text, &expected)) &&
        expected_text == sid && (EqualSid(owner, expected) ||
            (got_admin_verify && EqualSid(owner, admins_verify_storage.data())));
    std::array<uint8_t, SECURITY_MAX_SID_SIZE> system_storage{}, admins_storage{};
    DWORD system_size = static_cast<DWORD>(system_storage.size());
    DWORD admins_size = static_cast<DWORD>(admins_storage.size());
    const bool known_sids = CreateWellKnownSid(WinLocalSystemSid, nullptr, system_storage.data(), &system_size) &&
        CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admins_storage.data(), &admins_size);
    ACL_SIZE_INFORMATION acl_size{};
    bool exact_acl = known_sids && dacl &&
        GetAclInformation(dacl, &acl_size, sizeof(acl_size), AclSizeInformation) && acl_size.AceCount == 3;
    bool found_user = false, have_system = false, have_admins = false;
    for (DWORD i = 0; exact_acl && i < acl_size.AceCount; ++i) {
        LPVOID raw = nullptr;
        if (!GetAce(dacl, i, &raw) || !raw || static_cast<ACE_HEADER*>(raw)->AceType != ACCESS_ALLOWED_ACE_TYPE) {
            exact_acl = false; break;
        }
        const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw);
        PSID ace_sid = const_cast<PSID>(reinterpret_cast<const void*>(&ace->SidStart));
        if (ace->Mask != FILE_ALL_ACCESS) { exact_acl = false; break; }
        if (EqualSid(ace_sid, system_storage.data())) have_system = true;
        else if (EqualSid(ace_sid, admins_storage.data())) have_admins = true;
        else if (expected && EqualSid(ace_sid, expected)) found_user = true;
        else exact_acl = false;
    }
    if (expected) LocalFree(expected);
    LocalFree(existing);
    if (!verified_owner || !protected_dacl || !exact_acl || !found_user || !have_system || !have_admins)
        return fail(error, "topology journal ACL verification failed", verify);
    return regular_object(handle, directory, error);
}

bool secure_directory(const std::wstring& path, const std::wstring& sid,
                      std::string* error) {
    if (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        const DWORD code = GetLastError();
        const int needed = WideCharToMultiByte(CP_UTF8, 0, path.data(), static_cast<int>(path.size()),
            nullptr, 0, nullptr, nullptr);
        std::string display_path(needed > 0 ? static_cast<size_t>(needed) : 0, '\0');
        if (needed > 0) WideCharToMultiByte(CP_UTF8, 0, path.data(), static_cast<int>(path.size()),
            display_path.data(), needed, nullptr, nullptr);
        if (error) *error = "cannot create topology state directory " + display_path +
            " (" + std::to_string(code) + ")";
        return false;
    }
    HANDLE handle = CreateFileW(path.c_str(), READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return fail(error, "cannot open topology state directory safely", GetLastError());
    const bool secured = secure_object(handle, true, sid, error);
    CloseHandle(handle);
    return secured;
}

bool secure_file(HANDLE file, std::string* error) {
    std::wstring sid;
    if (!current_user_sid(sid)) return fail(error, "cannot identify the topology journal owner", GetLastError());
    return secure_object(file, false, sid, error);
}

bool lock(HANDLE file, OVERLAPPED& overlapped, std::string* error) {
    if (LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &overlapped)) return true;
    return fail(error, "cannot lock the topology journal", GetLastError());
}

void unlock(HANDLE file, OVERLAPPED& overlapped) {
    UnlockFileEx(file, 0, 1, 0, &overlapped);
}

uint64_t checksum(const FrameHeader& header, const uint8_t* payload) {
    FrameHeader copy = header;
    copy.checksum = 0;
    uint64_t hash = 14695981039346656037ull;
    const auto add = [&](const uint8_t* data, size_t size, uint64_t& value) {
        for (size_t i = 0; i < size; ++i) { value ^= data[i]; value *= 1099511628211ull; }
    };
    add(reinterpret_cast<const uint8_t*>(&copy), sizeof(copy), hash);
    add(payload, header.payload_size, hash);
    return hash;
}

bool read_exact(HANDLE file, void* data, DWORD size, DWORD& bytes) {
    bytes = 0;
    return ReadFile(file, data, size, &bytes, nullptr) != FALSE;
}

bool write_exact(HANDLE file, const void* data, DWORD size, std::string* error) {
    const auto* cursor = static_cast<const uint8_t*>(data);
    DWORD remaining = size;
    while (remaining) {
        DWORD written = 0;
        if (!WriteFile(file, cursor, remaining, &written, nullptr) || !written)
            return fail(error, "cannot append topology recovery state", GetLastError());
        cursor += written;
        remaining -= written;
    }
    return true;
}

bool load_unlocked(HANDLE file, std::vector<DisplayTopologyRecord>& records,
                   bool* partial_tail, std::string* error);

std::wstring default_directory() {
    wchar_t local[MAX_PATH]{};
    const DWORD size = GetEnvironmentVariableW(L"LOCALAPPDATA", local, static_cast<DWORD>(std::size(local)));
    if (!size || size >= std::size(local)) return {};
    return (std::filesystem::path(local) / L"Chast" / L"DisplayRecovery").wstring();
}

std::wstring path_from_handle(HANDLE file) {
    std::wstring path(32768, L'\0');
    const DWORD size = GetFinalPathNameByHandleW(file, path.data(), static_cast<DWORD>(path.size()),
                                                  FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!size || size >= path.size()) return {};
    path.resize(size);
    if (path.starts_with(L"\\\\?\\")) path.erase(0, 4);
    return path;
}

bool staged_destination(HANDLE file, std::wstring& staged, std::wstring& destination) {
    staged = path_from_handle(file);
    constexpr std::wstring_view marker = L".chast-stage-";
    const auto marker_at = staged.rfind(marker);
    if (marker_at == std::wstring::npos || marker_at == 0 || staged.size() - marker_at != marker.size() + 32)
        return false;
    for (size_t i = marker_at + marker.size(); i < staged.size(); ++i) {
        const wchar_t c = staged[i];
        if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) return false;
    }
    destination.assign(staged.data(), marker_at);
    return true;
}

bool publish_staged(HANDLE file, std::string* error) {
    std::wstring staged, destination;
    if (!staged_destination(file, staged, destination)) return true;
    if (!FlushFileBuffers(file)) return fail(error, "cannot flush the first complete topology journal frame", GetLastError());
    const size_t storage_size = sizeof(FILE_RENAME_INFO) + (destination.size() + 1) * sizeof(wchar_t);
    if (storage_size > MAXDWORD) return fail(error, "topology journal destination path is too long");
    std::vector<uint8_t> storage(storage_size);
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    rename->ReplaceIfExists = FALSE;
    rename->RootDirectory = nullptr;
    rename->FileNameLength = static_cast<DWORD>(destination.size() * sizeof(wchar_t));
    std::copy(destination.c_str(), destination.c_str() + destination.size() + 1, rename->FileName);
    if (!SetFileInformationByHandle(file, FileRenameInfo, rename, static_cast<DWORD>(storage.size())))
        return fail(error, "cannot atomically publish the first complete topology journal frame", GetLastError());
    return validate_display_topology_store_handle(file, destination, error);
}

bool create_staged_path(const std::wstring& destination, std::wstring& staged, std::string* error) {
    static constexpr wchar_t hex[] = L"0123456789abcdef";
    for (unsigned attempt = 0; attempt != 8; ++attempt) {
        std::array<uint8_t, 16> random{};
        if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()),
                BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            return fail(error, "cannot generate a unique staged topology journal name");
        staged = destination + L".chast-stage-";
        for (const uint8_t byte : random) {
            staged.push_back(hex[byte >> 4]);
            staged.push_back(hex[byte & 15]);
        }
        const DWORD attributes = GetFileAttributesW(destination.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES)
            return fail(error, "a topology journal is already pending");
        const DWORD inspect = GetLastError();
        if (inspect != ERROR_FILE_NOT_FOUND && inspect != ERROR_PATH_NOT_FOUND)
            return fail(error, "cannot inspect the final topology journal path", inspect);
        return true;
    }
    return fail(error, "cannot allocate a unique staged topology journal name");
}
} // namespace

std::wstring display_topology_store_path() {
    const auto directory = default_directory();
    return directory.empty() ? std::wstring() : (std::filesystem::path(directory) / L"display-topology.pending").wstring();
}

std::wstring display_persistent_mode_store_path() {
    const auto directory = default_directory();
    return directory.empty() ? std::wstring() : (std::filesystem::path(directory) / L"persistent-mode.pending").wstring();
}

HANDLE create_display_topology_store(const std::wstring& path, std::string* error) {
    if (error) error->clear();
    if (path.empty()) { fail(error, "topology journal path is unavailable"); return INVALID_HANDLE_VALUE; }
    std::wstring sid;
    if (!current_user_sid(sid)) { fail(error, "cannot identify the topology journal owner", GetLastError()); return INVALID_HANDLE_VALUE; }
    const auto directory = std::filesystem::path(path).parent_path().wstring();
    const auto local = default_directory();
    if (!local.empty() && _wcsicmp(directory.c_str(), local.c_str()) == 0) {
        const auto app_directory = std::filesystem::path(local).parent_path().wstring();
        if (!secure_directory(app_directory, sid, error)) return INVALID_HANDLE_VALUE;
    }
    if (!secure_directory(directory, sid, error)) return INVALID_HANDLE_VALUE;
    PSECURITY_DESCRIPTOR descriptor = security_descriptor(sid);
    if (!descriptor) { fail(error, "cannot build topology journal ACL", GetLastError()); return INVALID_HANDLE_VALUE; }
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
    HANDLE file = INVALID_HANDLE_VALUE;
    std::wstring staged;
    for (unsigned attempt = 0; attempt != 8; ++attempt) {
        if (!create_staged_path(path, staged, error)) break;
        file = CreateFileW(staged.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ, &attributes, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (file != INVALID_HANDLE_VALUE) break;
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) continue;
        fail(error, "cannot create a staged topology journal in the protected state directory", code);
        break;
    }
    LocalFree(descriptor);
    if (file == INVALID_HANDLE_VALUE) {
        if (error && error->empty()) fail(error, "cannot allocate a unique staged topology journal name");
        return INVALID_HANDLE_VALUE;
    }
    if (!secure_object(file, false, sid, error)) {
        CloseHandle(file);
        DeleteFileW(staged.c_str());
        return INVALID_HANDLE_VALUE;
    }
    return file;
}

HANDLE open_display_topology_store(const std::wstring& path, std::string* error) {
    if (error) error->clear();
    std::wstring sid;
    if (path.empty() || !current_user_sid(sid)) {
        fail(error, "cannot identify the topology journal path or owner", GetLastError());
        return INVALID_HANDLE_VALUE;
    }
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        fail(error, "topology journal is absent, inaccessible or still held by its recovery process", GetLastError());
        return INVALID_HANDLE_VALUE;
    }
    if (!secure_object(file, false, sid, error)) { CloseHandle(file); return INVALID_HANDLE_VALUE; }
    return file;
}

bool validate_display_topology_store_handle(HANDLE file, const std::wstring& path, std::string* error) {
    if (error) error->clear();
    const auto actual = path_from_handle(file);
    wchar_t full[32768]{};
    const DWORD size = GetFullPathNameW(path.c_str(), static_cast<DWORD>(std::size(full)), full, nullptr);
    if (path.empty() || actual.empty() || !size || size >= std::size(full) ||
        CompareStringOrdinal(actual.c_str(), -1, full, -1, TRUE) != CSTR_EQUAL)
        return fail(error, "recovery journal no longer names its expected file path");
    return GetFileType(file) == FILE_TYPE_DISK && secure_file(file, error);
}

bool append_display_topology_record(HANDLE file, DisplayTopologyRecordKind kind,
                                    const void* payload, size_t size, std::string* error) {
    if (error) error->clear();
    if (!file || file == INVALID_HANDLE_VALUE || (!payload && size) || !size || size > kMaxPayload ||
        kind < DisplayTopologyRecordKind::Recovery || kind > DisplayTopologyRecordKind::Identity)
        return fail(error, "invalid topology journal record");
    LARGE_INTEGER file_size{};
    if (!GetFileSizeEx(file, &file_size) || file_size.QuadPart < 0 ||
        static_cast<uint64_t>(file_size.QuadPart) > kMaxFile)
        return fail(error, "topology journal size is invalid or exceeds its limit", GetLastError());
    OVERLAPPED overlapped{};
    if (!lock(file, overlapped, error)) return false;
    std::vector<DisplayTopologyRecord> records;
    bool partial = false;
    const bool loaded = load_unlocked(file, records, &partial, error);
    if (!loaded) { unlock(file, overlapped); return false; }
    // Never retrofit ownership onto legacy evidence or replace a torn first
    // frame with a newly invented identity.
    if (kind == DisplayTopologyRecordKind::Identity && (partial || !records.empty())) {
        unlock(file, overlapped);
        return fail(error, "recovery identity must be the first complete frame of a new journal");
    }
    if (partial) {
        uint64_t end = 0;
        for (const auto& record : records) end += sizeof(FrameHeader) + record.payload.size();
        LARGE_INTEGER position{}; position.QuadPart = static_cast<LONGLONG>(end);
        if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN) || !SetEndOfFile(file)) {
            const DWORD code = GetLastError(); unlock(file, overlapped);
            return fail(error, "cannot discard an incomplete topology journal tail", code);
        }
    }
    uint64_t end = 0;
    for (const auto& record : records) end += sizeof(FrameHeader) + record.payload.size();
    const uint64_t total = end + sizeof(FrameHeader) + size;
    if (total > kMaxFile) { unlock(file, overlapped); return fail(error, "topology journal reached its safe size limit"); }
    LARGE_INTEGER position{}; position.QuadPart = static_cast<LONGLONG>(end);
    if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN)) {
        const DWORD code = GetLastError(); unlock(file, overlapped);
        return fail(error, "cannot seek the topology journal", code);
    }
    FrameHeader header{};
    header.kind = static_cast<uint32_t>(kind);
    header.payload_size = static_cast<uint32_t>(size);
    header.sequence = records.empty() ? 1 : records.back().sequence + 1;
    header.checksum = checksum(header, static_cast<const uint8_t*>(payload));
    const bool written = write_exact(file, &header, sizeof(header), error) &&
        write_exact(file, payload, static_cast<DWORD>(size), error) && FlushFileBuffers(file) &&
        publish_staged(file, error);
    if (!written && error && error->empty()) *error = "cannot flush the topology journal";
    unlock(file, overlapped);
    return written;
}

bool load_display_topology_records(HANDLE file, std::vector<DisplayTopologyRecord>& records,
                                   bool* partial_tail, std::string* error) {
    if (error) error->clear();
    if (!file || file == INVALID_HANDLE_VALUE) return fail(error, "invalid topology journal handle");
    OVERLAPPED overlapped{};
    if (!lock(file, overlapped, error)) return false;
    const bool loaded = load_unlocked(file, records, partial_tail, error);
    unlock(file, overlapped);
    return loaded;
}

namespace {
bool load_unlocked(HANDLE file, std::vector<DisplayTopologyRecord>& records,
                   bool* partial_tail, std::string* error) {
    if (partial_tail) *partial_tail = false;
    if (!file || file == INVALID_HANDLE_VALUE) return fail(error, "invalid topology journal handle");
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || static_cast<uint64_t>(size.QuadPart) > kMaxFile)
        return fail(error, "topology journal size is invalid or exceeds its limit", GetLastError());
    LARGE_INTEGER start{};
    if (!SetFilePointerEx(file, start, nullptr, FILE_BEGIN))
        return fail(error, "cannot seek the topology journal", GetLastError());
    records.clear();
    uint64_t consumed = 0, previous = 0;
    const uint64_t file_size = static_cast<uint64_t>(size.QuadPart);
    while (consumed < file_size) {
        if (file_size - consumed < sizeof(FrameHeader)) {
            if (partial_tail) *partial_tail = true;
            break;
        }
        FrameHeader header{};
        DWORD bytes = 0;
        if (!read_exact(file, &header, sizeof(header), bytes) || bytes != sizeof(header))
            return fail(error, "cannot read topology journal header", GetLastError());
        consumed += sizeof(header);
        if (header.magic != kMagic || header.version != kVersion || header.header_size != sizeof(FrameHeader) ||
            header.reserved || header.kind < static_cast<uint32_t>(DisplayTopologyRecordKind::Recovery) ||
            header.kind > static_cast<uint32_t>(DisplayTopologyRecordKind::Identity) ||
            (header.kind == static_cast<uint32_t>(DisplayTopologyRecordKind::Identity) && previous) ||
            !header.payload_size || header.payload_size > kMaxPayload || header.sequence != previous + 1)
            return fail(error, "topology journal contains an invalid frame");
        if (file_size - consumed < header.payload_size) {
            if (partial_tail) *partial_tail = true;
            break;
        }
        DisplayTopologyRecord record;
        record.kind = static_cast<DisplayTopologyRecordKind>(header.kind);
        record.sequence = header.sequence;
        record.payload.resize(header.payload_size);
        if (!read_exact(file, record.payload.data(), header.payload_size, bytes) || bytes != header.payload_size)
            return fail(error, "cannot read topology journal payload", GetLastError());
        consumed += header.payload_size;
        if (checksum(header, record.payload.data()) != header.checksum)
            return fail(error, "topology journal frame checksum is invalid");
        record.end_offset = consumed;
        previous = header.sequence;
        records.push_back(std::move(record));
    }
    return true;
}
} // namespace

bool retire_display_topology_store(HANDLE file, std::string* error) {
    if (error) error->clear();
    std::vector<DisplayTopologyRecord> records;
    bool partial = false;
    if (!load_display_topology_records(file, records, &partial, error) || records.empty() || partial ||
        records.back().kind != DisplayTopologyRecordKind::Terminal)
        return fail(error, "cannot retire a topology journal without a complete terminal result");
    if (!FlushFileBuffers(file)) return fail(error, "cannot flush the terminal topology result", GetLastError());
    const auto path = path_from_handle(file);
    if (path.empty()) return fail(error, "cannot resolve the topology journal path", GetLastError());
    const auto destination = path + L".last";
    std::vector<uint8_t> buffer(sizeof(FILE_RENAME_INFO) + (destination.size() + 1) * sizeof(wchar_t));
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
    rename->ReplaceIfExists = TRUE;
    rename->FileNameLength = static_cast<DWORD>(destination.size() * sizeof(wchar_t));
    std::copy(destination.c_str(), destination.c_str() + destination.size() + 1, rename->FileName);
    if (!SetFileInformationByHandle(file, FileRenameInfo, rename, static_cast<DWORD>(buffer.size())))
        return fail(error, "cannot retain the terminal topology result; pending journal remains", GetLastError());
    return true;
}

bool display_recovery_store_pending_at(const std::wstring& path, std::string* error) {
    if (path.empty()) return fail(error, "topology journal location is unavailable");
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            if (error) error->clear();
            return false;
        }
        return fail(error, "cannot inspect topology recovery journal", code);
    }
    if (error) *error = "a display recovery journal is pending; use --vdisplay recover";
    return true;
}

bool display_topology_store_pending(std::string* error) {
    return display_recovery_store_pending_at(display_topology_store_path(), error);
}

bool display_recovery_store_pending(std::string* error) {
    if (display_recovery_store_pending_at(display_topology_store_path(), error)) return true;
    if (error && !error->empty()) return false;
    return display_recovery_store_pending_at(display_persistent_mode_store_path(), error);
}

} // namespace chast
