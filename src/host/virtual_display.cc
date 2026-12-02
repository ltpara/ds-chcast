#include "chast/virtual_display.h"
#include "chast/machine_state_security.h"
#include "chast/display_privacy.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "win/display_change_lease.h"
#include "win/persistent_display_mode.h"
#include "win/display_installer.h"
#include "win/display_growth.h"
#include "win/virtual_display_probe.h"
#include "host/virtual_display_driver.h"
#include "win/display_driver_store.h"
#include "win/display_driver_lifecycle_store.h"
#include "win/display_driver_compensation_run.h"
#include "win/display_topology_store.h"
#include "win/display_recovery_identity.h"
#include "win/display_recovery_coordinator_approval.h"
#include "win/display_recovery_coordinator.h"
#include "win/display_recovery_coordinator_planner.h"
#include "win/display_recovery_coordinator_verify.h"
#include "win/display_recovery_coordinator_execute.h"
#include "win/display_driver_recovery_reservation.h"
#include <aclapi.h>
#include <bcrypt.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <sddl.h>
#include <setupapi.h>
#include <softpub.h>
#include <wincrypt.h>
#include <winternl.h>
#include <wintrust.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <functional>
#include <iterator>
#include <limits>
#include <set>
#include <utility>
#include <vector>

namespace chast {

// The guard owns every handle verification opened. A package file opened with
// FILE_SHARE_READ cannot be written, deleted or renamed by anyone else, and
// the directory handle adds the same protection to the directory itself.
struct VirtualDisplayPackageGuard::Impl {
    std::vector<HANDLE> handles;

    ~Impl() { close(); }

    void close() {
        for (HANDLE handle : handles) {
            if (handle != INVALID_HANDLE_VALUE) {
                CloseHandle(handle);
            }
        }
        handles.clear();
    }
};

VirtualDisplayPackageGuard::VirtualDisplayPackageGuard() = default;
VirtualDisplayPackageGuard::~VirtualDisplayPackageGuard() = default;
VirtualDisplayPackageGuard::VirtualDisplayPackageGuard(VirtualDisplayPackageGuard&&) noexcept =
    default;
VirtualDisplayPackageGuard& VirtualDisplayPackageGuard::operator=(
    VirtualDisplayPackageGuard&&) noexcept = default;

void VirtualDisplayPackageGuard::reset() {
    if (impl_ != nullptr) {
        impl_->close();
        impl_.reset();
    }
}

bool VirtualDisplayPackageGuard::active() const {
    return impl_ != nullptr && !impl_->handles.empty();
}

std::vector<uintptr_t> VirtualDisplayPackageGuard::native_handles() const {
    std::vector<uintptr_t> handles;
    if (impl_) for (HANDLE value : impl_->handles) handles.push_back(reinterpret_cast<uintptr_t>(value));
    return handles;
}

namespace {

std::string to_utf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size,
                        nullptr, nullptr);
    return out;
}

std::string new_install_transaction_id() {
    unsigned char bytes[16]{};
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return {};
    static constexpr char hex[] = "0123456789abcdef";
    std::string value;
    value.reserve(sizeof(bytes) * 2);
    for (const auto byte : bytes) {
        value.push_back(hex[byte >> 4]);
        value.push_back(hex[byte & 0x0f]);
    }
    return value;
}

std::string lower_ascii(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// Hardware ids and the service name are not localized, unlike the device
// description, so they are the only fields used to recognize a driver.
bool has_usbmmidd_marker(const std::string& value) {
    const auto identity = lower_ascii(value);
    return identity == "usbmmidd" || identity == "root\\usbmmidd";
}

// Opens the final path component without following a reparse point and
// refuses anything that is not the expected file or directory type.
bool open_no_follow(const std::wstring& path, DWORD access, DWORD share, bool directory,
                    HANDLE* out, std::string* error, bool* reparse = nullptr) {
    if (reparse != nullptr) {
        *reparse = false;
    }
    DWORD flags = FILE_FLAG_OPEN_REPARSE_POINT;
    if (directory) {
        flags |= FILE_FLAG_BACKUP_SEMANTICS;
    }
    HANDLE file = CreateFileW(path.c_str(), access, share, nullptr, OPEN_EXISTING, flags,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error != nullptr) {
            *error = "cannot open " + to_utf8(path) + " (error " +
                     std::to_string(GetLastError()) + ")";
        }
        return false;
    }
    FILE_ATTRIBUTE_TAG_INFO info{};
    if (!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &info, sizeof(info))) {
        if (error != nullptr) {
            *error = "cannot inspect " + to_utf8(path) + " (error " +
                     std::to_string(GetLastError()) + ")";
        }
        CloseHandle(file);
        return false;
    }
    const bool is_directory = (info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if ((info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        if (reparse != nullptr) {
            *reparse = true;
        }
        if (error != nullptr) {
            *error = to_utf8(path) + " is a reparse point";
        }
        CloseHandle(file);
        return false;
    }
    if (is_directory != directory) {
        if (reparse != nullptr) {
            *reparse = true;
        }
        if (error != nullptr) {
            *error = to_utf8(path) + (directory ? " is not a directory" : " is not a file");
        }
        CloseHandle(file);
        return false;
    }
    *out = file;
    return true;
}

bool read_handle_bytes(HANDLE file, const std::wstring& label, std::string* out,
                       std::string* error) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
        size.QuadPart > 512ll * 1024 * 1024) {
        if (error != nullptr) {
            *error = to_utf8(label) + " has an unusable size";
        }
        return false;
    }
    out->assign(static_cast<size_t>(size.QuadPart), '\0');
    size_t offset = 0;
    while (offset < out->size()) {
        DWORD read = 0;
        const DWORD want = static_cast<DWORD>(
            std::min<size_t>(out->size() - offset, static_cast<size_t>(1) << 20));
        if (!ReadFile(file, out->data() + offset, want, &read, nullptr)) {
            if (error != nullptr) {
                *error = "cannot read " + to_utf8(label) + " (error " +
                         std::to_string(GetLastError()) + ")";
            }
            return false;
        }
        if (read == 0) {
            break;
        }
        offset += read;
    }
    out->resize(offset);
    return true;
}

std::string trim_ascii(std::string text) {
    const auto not_space = [](unsigned char c) { return std::isspace(c) == 0; };
    text.erase(text.begin(), std::find_if(text.begin(), text.end(), not_space));
    text.erase(std::find_if(text.rbegin(), text.rend(), not_space).base(), text.end());
    return text;
}

bool read_file_bytes(const std::wstring& path, std::string* out, std::string* error) {
    HANDLE file = INVALID_HANDLE_VALUE;
    if (!open_no_follow(path, GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, false, &file,
                        error)) {
        return false;
    }
    const bool ok = read_handle_bytes(file, path, out, error);
    CloseHandle(file);
    return ok;
}

std::string hex_bytes(const unsigned char* data, size_t size) {
    static const char digits[] = "0123456789abcdef";
    std::string hex(size * 2, '0');
    for (size_t i = 0; i < size; ++i) {
        hex[i * 2] = digits[data[i] >> 4];
        hex[i * 2 + 1] = digits[data[i] & 0x0f];
    }
    return hex;
}

bool sha256_bytes_hex(const void* data, size_t size, std::string* hex, std::string* error) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        if (error != nullptr) {
            *error = "SHA-256 is unavailable";
        }
        return false;
    }
    DWORD object_size = 0;
    DWORD hash_size = 0;
    DWORD written = 0;
    bool ok = BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
                                reinterpret_cast<PUCHAR>(&object_size), sizeof(object_size),
                                &written, 0) >= 0 &&
              BCryptGetProperty(algorithm, BCRYPT_HASH_LENGTH,
                                reinterpret_cast<PUCHAR>(&hash_size), sizeof(hash_size),
                                &written, 0) >= 0;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::vector<unsigned char> object(object_size);
    std::vector<unsigned char> digest(hash_size);
    if (ok) {
        ok = BCryptCreateHash(algorithm, &hash, object.data(), object_size, nullptr, 0, 0) >= 0;
    }
    if (ok) {
        ok = BCryptHashData(hash, const_cast<PUCHAR>(static_cast<const UCHAR*>(data)),
                            static_cast<ULONG>(size), 0) >= 0 &&
             BCryptFinishHash(hash, digest.data(), hash_size, 0) >= 0;
    }
    if (hash != nullptr) {
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!ok) {
        if (error != nullptr) {
            *error = "SHA-256 could not be computed";
        }
        return false;
    }
    *hex = hex_bytes(digest.data(), digest.size());
    return true;
}

bool normalize_manifest_path(const std::string& input, std::string* out, std::string* error) {
    std::string path = trim_ascii(input);
    std::replace(path.begin(), path.end(), '\\', '/');
    if (path.empty()) {
        if (error != nullptr) {
            *error = "the manifest contains an empty path";
        }
        return false;
    }
    if (path.front() == '/' || path.find(':') != std::string::npos) {
        if (error != nullptr) {
            *error = "the manifest path " + path + " is absolute";
        }
        return false;
    }
    std::string normalized;
    size_t start = 0;
    while (start <= path.size()) {
        const size_t slash = path.find('/', start);
        const std::string part =
            path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (part.empty() || part == "." || part == "..") {
            if (error != nullptr) {
                *error = "the manifest path " + path + " escapes the package";
            }
            return false;
        }
        if (!normalized.empty()) {
            normalized.push_back('/');
        }
        normalized += part;
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    *out = normalized;
    return true;
}

bool is_hex_sha256(const std::string& value) {
    return value.size() == 64 &&
           std::all_of(value.begin(), value.end(),
                       [](unsigned char c) { return std::isxdigit(c) != 0; });
}

bool process_elevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    const BOOL ok =
        GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size);
    CloseHandle(token);
    return ok != FALSE && elevation.TokenIsElevated != 0;
}

constexpr wchar_t kSystemSid[] = L"S-1-5-18";
constexpr wchar_t kAdministratorsSid[] = L"S-1-5-32-544";
constexpr wchar_t kTrustedInstallerSid[] =
    L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464";
constexpr wchar_t kCreatorOwnerSid[] = L"S-1-3-0";

// Every bit that would let an ACE holder alter, rename or re-own the object.
constexpr DWORD kWriteAccessMask =
    FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES |
    FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;

enum class AclProfile {
    // %ProgramData%\chast and its record: SYSTEM or Administrators only.
    State,
    // Driver packages may live under Program Files (TrustedInstaller) or a
    // caller-supplied directory owned by the elevating user.
    Package,
};

bool enable_privilege(const wchar_t* name) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        return false;
    }
    LUID luid{};
    bool ok = LookupPrivilegeValueW(nullptr, name, &luid) != FALSE;
    if (ok) {
        TOKEN_PRIVILEGES privileges{};
        privileges.PrivilegeCount = 1;
        privileges.Privileges[0].Luid = luid;
        privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        SetLastError(ERROR_SUCCESS);
        ok = AdjustTokenPrivileges(token, FALSE, &privileges, sizeof(privileges), nullptr,
                                   nullptr) != FALSE &&
             GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(token);
    return ok;
}

bool sid_text(PSID sid, std::wstring* out) {
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text)) {
        return false;
    }
    *out = text;
    LocalFree(text);
    return true;
}

bool current_process_user_sid(std::wstring* out) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    DWORD bytes = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    std::vector<unsigned char> buffer(bytes);
    const bool ok =
        bytes != 0 &&
        GetTokenInformation(token, TokenUser, buffer.data(), bytes, &bytes) != FALSE;
    CloseHandle(token);
    if (!ok) {
        return false;
    }
    return sid_text(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, out);
}

bool acl_trusted(PSID owner, PACL acl, AclProfile profile) {
    if (owner == nullptr || acl == nullptr) {
        return false;
    }
    std::wstring owner_text;
    if (!sid_text(owner, &owner_text)) {
        return false;
    }
    std::set<std::wstring> owners = {kSystemSid, kAdministratorsSid};
    std::set<std::wstring> writers = owners;
    if (profile == AclProfile::Package) {
        owners.insert(kTrustedInstallerSid);
        writers.insert(kTrustedInstallerSid);
        // CREATOR OWNER resolves to the owner, which the check above limits.
        writers.insert(kCreatorOwnerSid);
    }
    std::wstring user;
    if (current_process_user_sid(&user) && profile != AclProfile::State) {
        owners.insert(user);
        writers.insert(user);
    }
    if (owners.find(owner_text) == owners.end()) {
        return false;
    }
    ACL_SIZE_INFORMATION size{};
    if (!GetAclInformation(acl, &size, sizeof(size), AclSizeInformation)) {
        return false;
    }
    for (DWORD index = 0; index < size.AceCount; ++index) {
        LPVOID raw = nullptr;
        if (!GetAce(acl, index, &raw) || raw == nullptr) {
            return false;
        }
        const auto* header = static_cast<const ACE_HEADER*>(raw);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
            // Object and callback ACEs share the mask offset but carry a
            // different SID layout; any write grant through them is refused.
            if ((header->AceType == ACCESS_ALLOWED_OBJECT_ACE_TYPE ||
                 header->AceType == ACCESS_ALLOWED_CALLBACK_ACE_TYPE ||
                 header->AceType == ACCESS_ALLOWED_CALLBACK_OBJECT_ACE_TYPE) &&
                (reinterpret_cast<const ACCESS_ALLOWED_ACE*>(raw)->Mask & kWriteAccessMask) !=
                    0) {
                return false;
            }
            continue;
        }
        const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw);
        if ((ace->Mask & kWriteAccessMask) == 0) {
            continue;
        }
        std::wstring sid;
        if (!sid_text(const_cast<PSID>(reinterpret_cast<const void*>(&ace->SidStart)), &sid) ||
            writers.find(sid) == writers.end()) {
            return false;
        }
    }
    return true;
}

bool handle_acl_trusted(HANDLE file, AclProfile profile, std::string* detail) {
    PSID owner = nullptr;
    PACL acl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD result =
        GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                        &owner, nullptr, &acl, nullptr, &descriptor);
    const bool trusted = result == ERROR_SUCCESS && acl_trusted(owner, acl, profile);
    if (descriptor != nullptr) {
        LocalFree(descriptor);
    }
    if (!trusted && detail != nullptr) {
        *detail = result == ERROR_SUCCESS
                      ? "its owner or DACL lets another account change it"
                      : "its security descriptor could not be read (error " +
                            std::to_string(result) + ")";
    }
    return trusted;
}

// Applies a protected DACL and, when needed, takes ownership as
// Administrators. SeRestorePrivilege is required to assign a new owner.
bool set_handle_security(HANDLE file, bool directory, std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    enable_privilege(L"SeRestorePrivilege");
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR current = nullptr;
    const DWORD read = GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner,
                                       nullptr, nullptr, nullptr, &current);
    std::wstring owner_text;
    const bool owner_ok = read == ERROR_SUCCESS && sid_text(owner, &owner_text) &&
                          (owner_text == kSystemSid || owner_text == kAdministratorsSid);
    if (current != nullptr) {
        LocalFree(current);
    }
    const wchar_t* sddl =
        directory ? L"D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;;GR;;;BU)"
                  : L"D:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FR;;;BU)";
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &descriptor,
                                                              nullptr)) {
        if (error != nullptr) {
            *error = "the protected DACL could not be built";
        }
        return false;
    }
    BOOL present = FALSE;
    PACL acl = nullptr;
    BOOL defaulted = FALSE;
    bool ok = GetSecurityDescriptorDacl(descriptor, &present, &acl, &defaulted) != FALSE &&
              present != FALSE;
    unsigned char administrators[SECURITY_MAX_SID_SIZE]{};
    DWORD administrators_size = static_cast<DWORD>(sizeof(administrators));
    ok = ok && CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, administrators,
                                  &administrators_size) != FALSE;
    if (ok) {
        SECURITY_INFORMATION info =
            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION;
        if (!owner_ok) {
            info |= OWNER_SECURITY_INFORMATION;
        }
        const DWORD result = SetSecurityInfo(
            file, SE_FILE_OBJECT, info,
            owner_ok ? nullptr : reinterpret_cast<PSID>(administrators), nullptr, acl, nullptr);
        if (result != ERROR_SUCCESS) {
            ok = false;
            if (error != nullptr) {
                *error = "the protected owner/DACL could not be applied (error " +
                         std::to_string(result) + ")";
            }
        }
    } else if (error != nullptr) {
        *error = "the protected DACL could not be read back";
    }
    LocalFree(descriptor);
    return ok;
}

std::wstring find_usbmmidd_display() {
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &device, 0); ++index) {
        if ((device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0) {
            DISPLAY_DEVICEW monitor{};
            monitor.cb = sizeof(monitor);
            for (DWORD child = 0; EnumDisplayDevicesW(device.DeviceName, child, &monitor,
                                                     EDD_GET_DEVICE_INTERFACE_NAME); ++child) {
                if (is_usbmmidd_monitor(monitor.DeviceID)) return device.DeviceName;
                monitor.cb = sizeof(monitor);
            }
        }
        device.cb = sizeof(device);
    }
    return {};
}

std::wstring utf8_to_wide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0);
    if (size <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

std::wstring program_data_dir() {
    wchar_t buffer[MAX_PATH]{};
    const DWORD size = GetEnvironmentVariableW(L"ProgramData", buffer,
                                               static_cast<DWORD>(std::size(buffer)));
    if (size == 0 || size >= std::size(buffer)) {
        return L"C:\\ProgramData";
    }
    return std::wstring(buffer, size);
}

std::wstring virtual_display_state_path() {
    return program_data_dir() + L"\\chast\\virtual-display.json";
}

std::wstring virtual_display_state_directory() {
    return program_data_dir() + L"\\chast";
}

void append_log(const std::wstring& path, const std::string& line) {
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        const std::wstring parent = path.substr(0, slash);
        // The state directory is only created by hardening, so a read-only
        // status command cannot leave an unprotected %ProgramData%\chast.
        const std::wstring state_dir = virtual_display_state_directory();
        if (CompareStringOrdinal(parent.c_str(), -1, state_dir.c_str(), -1, TRUE) !=
            CSTR_EQUAL) {
            CreateDirectoryW(parent.c_str(), nullptr);
        } else if (!process_can_harden_machine_state() ||
                   !machine_state_directory_trusted(state_dir, nullptr) ||
                   !machine_state_file_trusted(path, nullptr)) {
            return;
        }
    }
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    FILE_ATTRIBUTE_TAG_INFO info{};
    if (!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &info, sizeof(info)) ||
        (info.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        CloseHandle(file);
        return;
    }
    const std::string text = virtual_display_timestamp_utc() + " " + line + "\n";
    DWORD written = 0;
    WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    CloseHandle(file);
}

// Reads a file under the hardened state directory from a held handle and
// checks the handle's own owner/DACL, so a swapped path or a planted record
// is not trusted.
bool read_state_text(const std::wstring& path, std::string* text) {
    HANDLE file = INVALID_HANDLE_VALUE;
    std::string error;
    if (!open_no_follow(path, GENERIC_READ | READ_CONTROL,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, false, &file,
                        &error)) {
        return false;
    }
    const bool ok = handle_acl_trusted(file, AclProfile::State, nullptr) &&
                    read_handle_bytes(file, path, text, &error);
    CloseHandle(file);
    return ok;
}

VirtualDisplayPackageStatus verify_package_files(
    const std::wstring& package_dir, std::string* detail, std::string* package_version,
    std::string* package_sha256, std::vector<HANDLE>* locks) {
    const std::vector<std::string> required = {
        "deviceinstaller64.exe", "usbmmidd.inf",    "usbmmidd.cat", "x64/usbmmidd.dll",
        "win32/usbmmidd.dll",    "license.txt",     "manifest.sha256",
    };
    std::vector<HANDLE> held;
    const auto fail = [&held](VirtualDisplayPackageStatus status) {
        for (HANDLE handle : held) {
            CloseHandle(handle);
        }
        held.clear();
        return status;
    };
    std::wstring dir = package_dir;
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) {
        dir.pop_back();
    }
    std::string error;
    bool reparse = false;
    HANDLE directory = INVALID_HANDLE_VALUE;
    if (!open_no_follow(dir, READ_CONTROL | FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                        FILE_SHARE_READ, true, &directory, &error, &reparse)) {
        if (detail != nullptr) {
            *detail = error;
        }
        return reparse ? VirtualDisplayPackageStatus::UntrustedAcl
                       : VirtualDisplayPackageStatus::Missing;
    }
    held.push_back(directory);
    std::string acl_detail;
    if (!handle_acl_trusted(directory, AclProfile::Package, &acl_detail)) {
        if (detail != nullptr) {
            *detail = "the driver package directory is not trustworthy: " + acl_detail;
        }
        return fail(VirtualDisplayPackageStatus::UntrustedAcl);
    }
    const std::wstring manifest_path = dir + L"\\manifest.sha256";
    HANDLE manifest = INVALID_HANDLE_VALUE;
    if (!open_no_follow(manifest_path, GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, false,
                        &manifest, &error, &reparse)) {
        if (detail != nullptr) {
            *detail = error;
        }
        return fail(reparse ? VirtualDisplayPackageStatus::UntrustedAcl
                            : VirtualDisplayPackageStatus::Missing);
    }
    held.push_back(manifest);
    if (!handle_acl_trusted(manifest, AclProfile::Package, &acl_detail)) {
        if (detail != nullptr) {
            *detail = "manifest.sha256 is not trustworthy: " + acl_detail;
        }
        return fail(VirtualDisplayPackageStatus::UntrustedAcl);
    }
    std::string manifest_text;
    if (!read_handle_bytes(manifest, manifest_path, &manifest_text, &error)) {
        if (detail != nullptr) {
            *detail = error;
        }
        return fail(VirtualDisplayPackageStatus::Missing);
    }
    std::vector<VirtualDisplayManifestEntry> entries;
    if (!parse_virtual_display_manifest(manifest_text, &entries, &error)) {
        if (detail != nullptr) {
            *detail = "manifest.sha256: " + error;
        }
        return fail(VirtualDisplayPackageStatus::Missing);
    }
    std::set<std::string> listed;
    for (const VirtualDisplayManifestEntry& entry : entries) {
        listed.insert(lower_ascii(entry.path));
    }
    for (const std::string& name : required) {
        if (name == "manifest.sha256") {
            continue;
        }
        if (listed.find(lower_ascii(name)) == listed.end()) {
            if (detail != nullptr) {
                *detail = "manifest.sha256 does not list " + name;
            }
            return fail(VirtualDisplayPackageStatus::Missing);
        }
    }
    for (const VirtualDisplayManifestEntry& entry : entries) {
        const std::wstring path = dir + L"\\" + utf8_to_wide(entry.path);
        HANDLE file = INVALID_HANDLE_VALUE;
        if (!open_no_follow(path, GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, false, &file,
                            &error, &reparse)) {
            if (detail != nullptr) {
                *detail = error;
            }
            return fail(reparse ? VirtualDisplayPackageStatus::UntrustedAcl
                                : VirtualDisplayPackageStatus::Missing);
        }
        held.push_back(file);
        if (!handle_acl_trusted(file, AclProfile::Package, &acl_detail)) {
            if (detail != nullptr) {
                *detail = entry.path + " is not trustworthy: " + acl_detail;
            }
            return fail(VirtualDisplayPackageStatus::UntrustedAcl);
        }
        // The handle is read-only and shared only for reading, so the bytes
        // hashed here cannot change before the elevated installer runs.
        std::string bytes;
        std::string digest;
        if (!read_handle_bytes(file, path, &bytes, &error) ||
            !sha256_bytes_hex(bytes.data(), bytes.size(), &digest, &error)) {
            if (detail != nullptr) {
                *detail = error;
            }
            return fail(VirtualDisplayPackageStatus::Missing);
        }
        if (lower_ascii(digest) != lower_ascii(entry.sha256)) {
            if (detail != nullptr) {
                *detail = entry.path + " does not match its manifest hash";
            }
            return fail(VirtualDisplayPackageStatus::HashMismatch);
        }
    }
    // SOURCE.txt is informational, so an untrusted or unreadable copy is
    // simply ignored instead of failing an otherwise valid package.
    const std::wstring source_path = dir + L"\\SOURCE.txt";
    HANDLE source = INVALID_HANDLE_VALUE;
    if (open_no_follow(source_path, GENERIC_READ | READ_CONTROL, FILE_SHARE_READ, false, &source,
                       &error, &reparse) &&
        handle_acl_trusted(source, AclProfile::Package, nullptr)) {
        std::string source_text;
        if (read_handle_bytes(source, source_path, &source_text, &error)) {
            size_t start = 0;
            while (start <= source_text.size()) {
                const size_t end = source_text.find('\n', start);
                std::string line = source_text.substr(
                    start, end == std::string::npos ? std::string::npos : end - start);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                const size_t colon = line.find(':');
                if (colon != std::string::npos) {
                    const std::string key = lower_ascii(trim_ascii(line.substr(0, colon)));
                    const std::string value = trim_ascii(line.substr(colon + 1));
                    if (key == "version" && package_version != nullptr) {
                        *package_version = value;
                    } else if (key == "sha256" && package_sha256 != nullptr &&
                               is_hex_sha256(value)) {
                        *package_sha256 = lower_ascii(value);
                    }
                }
                if (end == std::string::npos) {
                    break;
                }
                start = end + 1;
            }
        }
    }
    if (source != INVALID_HANDLE_VALUE) {
        CloseHandle(source);
    }
    if (package_sha256 != nullptr && package_sha256->empty()) {
        std::string digest;
        if (sha256_bytes_hex(manifest_text.data(), manifest_text.size(), &digest, &error)) {
            *package_sha256 = digest;
        }
    }
    // The official package ships deviceinstaller64.exe unsigned; the WHQL
    // catalog is the signature Windows trusts for the driver payload, so the
    // catalog is checked instead of the installer binary.
    if (!verify_catalog_signature(dir + L"\\usbmmidd.cat", &error)) {
        if (detail != nullptr) {
            *detail = "usbmmidd.cat is not trusted: " + error;
        }
        return fail(VirtualDisplayPackageStatus::SignatureMismatch);
    }
    if (detail != nullptr) {
        *detail = "driver package verified (" + std::to_string(entries.size()) + " files)";
    }
    if (locks != nullptr) {
        *locks = std::move(held);
    } else {
        for (HANDLE handle : held) {
            CloseHandle(handle);
        }
    }
    return VirtualDisplayPackageStatus::Ok;
}

class UsbmmiddProvider final : public VirtualDisplayProvider {
  public:
    explicit UsbmmiddProvider(std::wstring package_dir)
        : package_dir_(std::move(package_dir)) {}

    VirtualDisplayProviderKind kind() const override {
        return VirtualDisplayProviderKind::Usbmmidd;
    }

    VirtualDisplayStatus status() const override {
        return classify_virtual_display_probe(probe_virtual_display());
    }

    std::vector<VirtualDisplayMode> modes() const override {
        std::vector<VirtualDisplayMode> live;
        const std::wstring device = find_usbmmidd_display();
        if (!device.empty()) {
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            std::set<std::array<uint32_t, 3>> seen;
            for (DWORD index = 0; EnumDisplaySettingsW(device.c_str(), index, &mode); ++index) {
                if (mode.dmPelsWidth < 640 || mode.dmPelsHeight < 480) {
                    continue;
                }
                if (seen.insert({mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency})
                        .second) {
                    live.push_back({mode.dmPelsWidth, mode.dmPelsHeight,
                                    mode.dmDisplayFrequency});
                }
            }
        }
        if (live.empty()) {
            return usbmmidd_default_modes();
        }
        std::vector<VirtualDisplayMode> documented;
        for (const VirtualDisplayMode& mode : live) {
            for (const VirtualDisplayMode& known : usbmmidd_default_modes()) {
                if (mode.width == known.width && mode.height == known.height) {
                    documented.push_back(mode);
                    break;
                }
            }
        }
        return documented.empty() ? usbmmidd_default_modes() : documented;
    }

    bool install(std::string* error, const DisplayChangeLease* owner = nullptr) override {
        return install_with_transaction(error, owner, nullptr);
    }

    bool install_transaction(std::string* error, const DisplayChangeLease* owner,
                             const VirtualDisplayInstallTransaction* transaction) override {
        return install_with_transaction(error, owner, transaction);
    }

    bool uninstall(std::string* error, const DisplayChangeLease* owner = nullptr) override {
        auto lease = owner ? owner->share_topology(error) : DisplayChangeLease::topology(error);
        if (!lease) return false;
        const VirtualDisplayProbe probe = probe_virtual_display();
        if (!usable_virtual_display_probe(probe, error)) return false;
        if (!probe.adapter_present && !probe.service_registered) {
            return true;
        }
        VirtualDisplayPackageGuard guard;
        std::string detail;
        std::string package_sha256;
        const VirtualDisplayPackageStatus check =
            verify_virtual_display_package(package_dir_, &detail, nullptr, &package_sha256, &guard);
        if (check != VirtualDisplayPackageStatus::Ok) {
            if (error != nullptr) {
                *error = "the usbmmidd package directory is missing or untrusted; cannot "
                         "uninstall the driver: " +
                         detail;
            }
            return false;
        }
        return run_driver_lifecycle(false, *lease, guard, nullptr, error, package_sha256);
    }

  private:
    bool install_with_transaction(std::string* error, const DisplayChangeLease* owner,
                                  const VirtualDisplayInstallTransaction* transaction) {
        auto lease = owner ? owner->share_topology(error) : DisplayChangeLease::topology(error);
        if (!lease) return false;
        VirtualDisplayPackageGuard guard;
        std::string detail;
        const VirtualDisplayPackageStatus check =
            verify_virtual_display_package(package_dir_, &detail, nullptr, nullptr, &guard);
        if (check != VirtualDisplayPackageStatus::Ok) {
            if (error != nullptr) {
                *error = detail;
            }
            return false;
        }
        const VirtualDisplayProbe probe = probe_virtual_display();
        if (!usable_virtual_display_probe(probe, error)) return false;
        if (probe.adapter_present || probe.service_registered) {
            if (transaction) {
                if (error) *error = "the driver appeared before this install transaction launched";
                return false;
            }
            return true;
        }
        if (transaction && (!transaction->resulting.owned || transaction->resulting.transaction_id.empty() ||
            transaction->resulting.package_sha256.empty())) {
            if (error) *error = "the durable install ownership transaction is incomplete";
            return false;
        }
        return run_driver_lifecycle(true, *lease, guard, transaction, error);
    }

    bool run_driver_lifecycle(bool installing, const DisplayChangeLease& lease,
                              const VirtualDisplayPackageGuard& guard,
                              const VirtualDisplayInstallTransaction* transaction,
                              std::string* error, const std::string& verified_package_sha256 = {}) {
        const auto packages = guard.native_handles();
        HANDLE lifecycle_file = INVALID_HANDLE_VALUE;
        struct LifecycleClose {
            HANDLE& file;
            ~LifecycleClose() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
        } lifecycle_close{lifecycle_file};
        std::string lifecycle_id;
        if (!installing) {
            VirtualDisplayProbe baseline;
            DisplayDriverRestoreBaseline restore;
            if (!capture_display_driver_restore_baseline(verified_package_sha256, baseline, restore, error)) return false;
            lifecycle_id = new_display_driver_lifecycle_id(error);
            if (lifecycle_id.empty()) return false;
            lifecycle_file = create_display_driver_lifecycle_store(display_driver_lifecycle_pending_path(),
                lifecycle_id, baseline, error, &restore);
            if (lifecycle_file == INVALID_HANDLE_VALUE) return false;
        }
        const bool completed = run_usbmmidd_driver_lifecycle(installing,
            [&](const std::vector<std::wstring>& args, uint32_t timeout, uint32_t* code, std::string* detail) {
                const auto action = args[0] == L"install" ? DisplayDriverAction::Install :
                    args[0] == L"stop" ? DisplayDriverAction::Stop : DisplayDriverAction::Remove;
                if (!installing && action == DisplayDriverAction::Remove) {
                    const auto before_remove = probe_virtual_display();
                    if (!append_display_driver_lifecycle_store(lifecycle_file,
                            DisplayDriverLifecyclePhase::RemoveIntent, before_remove, detail)) return false;
                }
                DWORD result = 1;
                DisplayDriverEffectRequest effect{action, probe_virtual_display()};
                effect.durable_path = display_driver_pending_path();
                if (!installing) {
                    effect.lifecycle_store = lifecycle_file;
                    effect.lifecycle_operation_id = lifecycle_id;
                }
                if (effect.action == DisplayDriverAction::Install && transaction) {
                    effect.install_metadata.transaction_id = transaction->resulting.transaction_id;
                    effect.install_metadata.package_sha256 = transaction->resulting.package_sha256;
                    effect.install_metadata.previous_present = transaction->previous_present;
                    if (transaction->previous_present)
                        effect.install_metadata.previous_record_json = virtual_display_install_json(transaction->previous);
                    effect.install_metadata.resulting_record_json = virtual_display_install_json(transaction->resulting);
                }
                const bool done = run_display_installer(installer_path(), args, package_dir_, timeout,
                    &result, detail, lease, packages, {}, nullptr, &effect);
                *code = result;
                if (!installing && done) {
                    const auto observed = probe_virtual_display();
                    const auto phase = action == DisplayDriverAction::Stop
                        ? DisplayDriverLifecyclePhase::StopConfirmed
                        : DisplayDriverLifecyclePhase::RemoveConfirmed;
                    if (!append_display_driver_lifecycle_store(lifecycle_file, phase, observed, detail)) return false;
                }
                return done;
            },
            [&](std::string* detail) {
                return wait_for_virtual_display_probe([&](const VirtualDisplayProbe& current) {
                    const bool present = current.adapter_present || current.service_registered;
                    return installing ? present : !present;
                }, 60000, detail);
            }, error);
        if (installing) return completed;
        DisplayDriverLifecycleState lifecycle_state;
        const std::string operation_error = error ? *error : std::string();
        std::string lifecycle_error;
        if (!load_display_driver_lifecycle_store(lifecycle_file, lifecycle_state, &lifecycle_error)) {
            if (error) *error = operation_error.empty() ? lifecycle_error
                : operation_error + "; lifecycle journal inspection failed: " + lifecycle_error;
            return false;
        }
        if (lifecycle_state.phase == DisplayDriverLifecyclePhase::RemoveConfirmed) {
            if (!retire_display_driver_lifecycle_store(lifecycle_file, &lifecycle_error)) {
                if (error) *error = operation_error.empty() ? lifecycle_error
                    : operation_error + "; lifecycle retirement failed: " + lifecycle_error;
                return false;
            }
        } else if (completed) {
            if (error) *error = "uninstall reported success without a durable remove confirmation; lifecycle remains pending";
            return false;
        }
        if (!completed && error) *error = operation_error;
        return completed;
    }

  public:

    bool set_monitor_count(uint32_t count, std::string* error, const DisplayChangeLease* owner = nullptr,
                           bool attach = true) override {
        if (!attach && !owner) {
            if (error) *error = "raw monitor creation requires the outer recovery owner's capability";
            return false;
        }
        if (count > kMaxVirtualDisplayMonitors) {
            if (error != nullptr) {
                *error = "usbmmidd supports at most " +
                         std::to_string(kMaxVirtualDisplayMonitors) + " virtual monitors";
            }
            return false;
        }
        auto lease = owner ? owner->share_topology(error) : DisplayChangeLease::topology(error);
        if (!lease) return false;
        const VirtualDisplayProbe probe = probe_virtual_display();
        if (!usable_virtual_display_probe(probe, error)) return false;
        if (!probe.adapter_present && !probe.service_registered) {
            if (error != nullptr) {
                *error = "usbmmidd is not installed";
            }
            return false;
        }
        if (probe.active_monitors == count) {
            return !attach || count == 0 || attach_virtual_display_outputs(count, error, lease.get());
        }
        if (attach && probe.active_monitors < count) {
            // Take the topology snapshot before enableidd can auto-attach an
            // output. The inner raw call shares this exact recovery owner.
            return create_and_attach_virtual_display_outputs(count, *lease,
                [&](const DisplayChangeLease& recovery, std::string* detail) {
                    return set_monitor_count(count, detail, &recovery, false);
                }, error);
        }
        if (attach && probe.active_monitors > count) {
            // A removal cannot be rolled back through usbmmidd's count-only
            // interface. Still place the command and its CCD aftermath under
            // the same durable layout guardian; unknown effects stay pending.
            return change_and_attach_virtual_display_outputs(count, *lease,
                [&](const DisplayChangeLease& recovery, std::string* detail) {
                    return set_monitor_count(count, detail, &recovery, false);
                }, error);
        }
        VirtualDisplayPackageGuard guard;
        std::string detail;
        const VirtualDisplayPackageStatus check =
            verify_virtual_display_package(package_dir_, &detail, nullptr, nullptr, &guard);
        if (check != VirtualDisplayPackageStatus::Ok) {
            if (error != nullptr) {
                *error = "the usbmmidd package is required to change the monitor count: " +
                         detail;
            }
            return false;
        }
        auto expected = probe;
        const auto check_before_command = [&] {
            const auto current = probe_virtual_display();
            if (!usable_virtual_display_probe(current, error)) return false;
            if (same_virtual_display_inventory(expected, current)) return true;
            if (error) *error = "virtual display inventory changed before the next command";
            return false;
        };
        uint32_t current = expected.active_monitors;
        while (current < count) {
            if (!check_before_command()) return false;
            DWORD code = 1;
            if (!run_display_installer(installer_path(), {L"enableidd", L"1"}, package_dir_, 120000, &code,
                                       error, *lease, guard.native_handles(), {}, &expected)) {
                return false;
            }
            if (code != 0) {
                if (error != nullptr) {
                    *error = "deviceinstaller64 enableidd exited with code " +
                             std::to_string(code);
                }
                return false;
            }
            VirtualDisplayProbe observed;
            if (!wait_for_virtual_display_probe(
                    [&](const VirtualDisplayProbe& value) {
                        return !same_virtual_display_inventory(expected, value);
                    },
                    30000, error, &observed)) {
                return false;
            }
            if (!verify_virtual_display_step(expected, observed, true, error)) return false;
            if (!confirm_display_growth_step(*lease, observed, error)) return false;
            expected = observed;
            current = observed.active_monitors;
        }
        while (current > count) {
            if (!check_before_command()) return false;
            DWORD code = 1;
            if (!run_display_installer(installer_path(), {L"enableidd", L"0"}, package_dir_, 120000, &code,
                                       error, *lease, guard.native_handles(), {}, &expected, nullptr, false)) {
                return false;
            }
            if (code != 0) {
                if (error != nullptr) {
                    *error = "deviceinstaller64 enableidd exited with code " +
                             std::to_string(code);
                }
                return false;
            }
            VirtualDisplayProbe observed;
            if (!wait_for_virtual_display_probe(
                    [&](const VirtualDisplayProbe& value) {
                        return !same_virtual_display_inventory(expected, value);
                    },
                    30000, error, &observed)) {
                return false;
            }
            if (!verify_virtual_display_step(expected, observed, false, error) ||
                !confirm_display_growth_step(*lease, observed, error)) return false;
            expected = observed;
            current = observed.active_monitors;
        }
        return !attach || count == 0 || attach_virtual_display_outputs(count, error, lease.get());
    }

    bool select_mode(const VirtualDisplayMode& mode, std::string* error, const DisplayChangeLease* owner = nullptr) override {
        if (mode.width == 0 || mode.height == 0) {
            if (error != nullptr) {
                *error = "the requested virtual display mode is empty";
            }
            return false;
        }
        auto lease = owner ? owner->share_topology(error) : DisplayChangeLease::topology(error);
        if (!lease || !attach_virtual_display_outputs(1, error, lease.get())) return false;
        const std::wstring device = find_usbmmidd_display();
        if (device.empty()) {
            if (error != nullptr) {
                *error = "no usbmmidd display is active";
            }
            return false;
        }
        return set_persistent_display_mode(device, mode, *lease, error);
    }

  private:
    std::wstring installer_path() const {
        return package_dir_ + L"\\deviceinstaller64.exe";
    }

    std::wstring package_dir_;
};

}  // namespace

bool is_usbmmidd_monitor(const std::wstring& monitor_interface) {
    if (monitor_interface.empty()) return false;
    HDEVINFO info = SetupDiCreateDeviceInfoList(nullptr, nullptr);
    if (info == INVALID_HANDLE_VALUE) return false;
    SP_DEVICE_INTERFACE_DATA iface{};
    iface.cbSize = sizeof(iface);
    SP_DEVINFO_DATA device{};
    device.cbSize = sizeof(device);
    DWORD needed = 0;
    bool matched = false;
    if (SetupDiOpenDeviceInterfaceW(info, monitor_interface.c_str(), 0, &iface)) {
        SetupDiGetDeviceInterfaceDetailW(info, &iface, nullptr, 0, &needed, nullptr);
        if (needed >= sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) && needed < 65536) {
            std::vector<BYTE> storage(needed);
            auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(storage.data());
            detail->cbSize = sizeof(*detail);
            if (SetupDiGetDeviceInterfaceDetailW(info, &iface, detail, needed, nullptr, &device)) {
                DEVINST node = device.DevInst;
                for (int depth = 0; depth < 8; ++depth) {
                    DEVINST parent = 0;
                    if (CM_Get_Parent(&parent, node, 0) != CR_SUCCESS) break;
                    node = parent;
                    for (ULONG property : {ULONG(CM_DRP_HARDWAREID), ULONG(CM_DRP_SERVICE)}) {
                        wchar_t values[4096]{};
                        ULONG size = sizeof(values) - 2 * sizeof(wchar_t);
                        if (CM_Get_DevNode_Registry_PropertyW(node, property, nullptr, values,
                                                             &size, 0) != CR_SUCCESS) continue;
                        for (const wchar_t* value = values; *value; value += wcslen(value) + 1) {
                            matched = matched || has_usbmmidd_marker(to_utf8(value));
                        }
                    }
                    if (matched) break;
                }
            }
        }
    }
    SetupDiDestroyDeviceInfoList(info);
    return matched;
}

bool virtual_display_privacy_busy() {
    HANDLE lease = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\chast-display-privacy-v1");
    if (lease) {
        CloseHandle(lease);
        return true;
    }
    return GetLastError() != ERROR_FILE_NOT_FOUND;
}

std::wstring virtual_display_device_name(const std::wstring& monitor_interface) {
    if (!is_usbmmidd_monitor(monitor_interface)) return {};
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &device, 0); ++index) {
        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        for (DWORD child = 0; EnumDisplayDevicesW(device.DeviceName, child, &monitor,
                                                 EDD_GET_DEVICE_INTERFACE_NAME); ++child) {
            if (_wcsicmp(monitor.DeviceID, monitor_interface.c_str()) == 0 &&
                (device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) {
                return device.DeviceName;
            }
            monitor.cb = sizeof(monitor);
        }
        device.cb = sizeof(device);
    }
    return {};
}

VirtualDisplayStatus classify_virtual_display_probe(const VirtualDisplayProbe& probe) {
    VirtualDisplayStatus status;
    if (!probe.platform_supported) {
        status.state = VirtualDisplayState::Unsupported;
        status.detail = probe.platform_reason.empty()
                            ? "virtual displays are not supported on this platform"
                            : probe.platform_reason;
        return status;
    }
    if (!probe.scan_error.empty()) {
        status.state = VirtualDisplayState::Error;
        status.detail = probe.scan_error;
        return status;
    }
    if (!probe.conflicting_driver.empty()) {
        status.state = VirtualDisplayState::Error;
        status.detail = "another virtual display driver is present: " + probe.conflicting_driver;
        return status;
    }
    status.provider = VirtualDisplayProviderKind::Usbmmidd;
    status.max_monitors = kMaxVirtualDisplayMonitors;
    status.active_monitors = std::min(probe.active_monitors, kMaxVirtualDisplayMonitors);
    if (probe.active_monitors > 0) {
        status.state = VirtualDisplayState::Active;
        status.detail = "usbmmidd is serving " + std::to_string(status.active_monitors) +
                        " virtual monitor(s)";
    } else if (probe.adapter_present || probe.service_registered) {
        status.state = VirtualDisplayState::Installed;
        status.detail = "usbmmidd is installed but no virtual monitor is active";
    } else {
        status.state = VirtualDisplayState::NotInstalled;
        status.detail = "usbmmidd is not installed";
    }
    return status;
}

VirtualDisplayProbe probe_virtual_display() {
    VirtualDisplayProbe probe;
    probe.platform_supported = virtual_display_platform_supported(&probe.platform_reason);
    if (!probe.platform_supported) {
        return probe;
    }
    return scan_virtual_display_devices();
}

VirtualDisplayProviderKind detect_virtual_display_provider() {
    const VirtualDisplayProbe probe = probe_virtual_display();
    if (!usable_virtual_display_probe(probe, nullptr)) {
        return VirtualDisplayProviderKind::None;
    }
    return (probe.adapter_present || probe.service_registered)
               ? VirtualDisplayProviderKind::Usbmmidd
               : VirtualDisplayProviderKind::None;
}

VirtualDisplayMode select_virtual_display_mode(const std::vector<VirtualDisplayMode>& modes,
                                               uint32_t width, uint32_t height) {
    if (modes.empty()) {
        return {1920, 1080, 60};
    }
    if (width == 0 || height == 0) {
        return modes.front();
    }
    const VirtualDisplayMode* exact = nullptr;
    for (const VirtualDisplayMode& mode : modes) {
        if (mode.width == width && mode.height == height &&
            (exact == nullptr || mode.refresh_hz > exact->refresh_hz)) {
            exact = &mode;
        }
    }
    if (exact != nullptr) {
        return *exact;
    }
    const double requested_ratio = static_cast<double>(width) / static_cast<double>(height);
    const uint64_t requested_area = static_cast<uint64_t>(width) * height;
    const VirtualDisplayMode* best = nullptr;
    double best_ratio_delta = std::numeric_limits<double>::max();
    uint64_t best_area_delta = std::numeric_limits<uint64_t>::max();
    for (const VirtualDisplayMode& mode : modes) {
        if (mode.width == 0 || mode.height == 0) {
            continue;
        }
        const double ratio_delta =
            std::abs(static_cast<double>(mode.width) / static_cast<double>(mode.height) -
                     requested_ratio);
        const uint64_t area = static_cast<uint64_t>(mode.width) * mode.height;
        const uint64_t area_delta = area > requested_area ? area - requested_area
                                                          : requested_area - area;
        if (best == nullptr || ratio_delta < best_ratio_delta ||
            (ratio_delta == best_ratio_delta &&
             (area_delta < best_area_delta ||
              (area_delta == best_area_delta &&
               (mode.width < best->width ||
                (mode.width == best->width && mode.height < best->height)))))) {
            best = &mode;
            best_ratio_delta = ratio_delta;
            best_area_delta = area_delta;
        }
    }
    return best != nullptr ? *best : modes.front();
}

const std::vector<VirtualDisplayMode>& usbmmidd_default_modes() {
    static const std::vector<VirtualDisplayMode> modes = {
        {800, 600, 60},   {1024, 768, 60},  {1280, 720, 60},  {1280, 800, 60},
        {1280, 1024, 60}, {1360, 768, 60},  {1440, 900, 60},  {1600, 900, 60},
        {1680, 1050, 60}, {1920, 1080, 60}, {1920, 1200, 60}, {2048, 1152, 60},
        {2560, 1440, 60}, {2560, 1600, 60}, {3840, 2160, 60},
    };
    return modes;
}

const char* virtual_display_provider_name(VirtualDisplayProviderKind kind) {
    switch (kind) {
        case VirtualDisplayProviderKind::None:
            return "none";
        case VirtualDisplayProviderKind::Usbmmidd:
            return "usbmmidd";
        case VirtualDisplayProviderKind::Vdd:
            return "vdd";
    }
    return "none";
}

const char* virtual_display_state_name(VirtualDisplayState state) {
    switch (state) {
        case VirtualDisplayState::Unsupported:
            return "unsupported";
        case VirtualDisplayState::NotInstalled:
            return "not_installed";
        case VirtualDisplayState::Installed:
            return "installed";
        case VirtualDisplayState::Active:
            return "active";
        case VirtualDisplayState::Error:
            return "error";
    }
    return "unsupported";
}

VirtualDisplayPlan plan_virtual_display(VirtualDisplayPolicy policy,
                                        uint32_t requested_monitors,
                                        const std::string& requested_resolution,
                                        const std::vector<VirtualDisplayMode>& modes,
                                        const VirtualDisplayStatus& status,
                                        bool active_display_present) {
    VirtualDisplayPlan plan;
    if (policy == VirtualDisplayPolicy::Off) {
        plan.reason = "virtual display management is off";
        return plan;
    }
    if (status.state == VirtualDisplayState::Unsupported) {
        plan.action = VirtualDisplayAction::Skip;
        plan.reason = "virtual display is not supported: " + status.detail;
        return plan;
    }
    if (status.state == VirtualDisplayState::Error) {
        plan.action = VirtualDisplayAction::Skip;
        plan.reason = "virtual display cannot be managed: " + status.detail;
        return plan;
    }
    if (status.state == VirtualDisplayState::NotInstalled) {
        plan.action = VirtualDisplayAction::Skip;
        plan.reason = "the usbmmidd driver is not installed; run chast-setup with "
                      "--virtual-display to install it";
        return plan;
    }
    if (policy == VirtualDisplayPolicy::Auto && active_display_present) {
        plan.action = VirtualDisplayAction::Skip;
        plan.reason = "a display is already active; leaving the topology unchanged";
        return plan;
    }
    plan.action = VirtualDisplayAction::Ensure;
    plan.target_monitors =
        requested_monitors == 0 ? 1 : std::min(requested_monitors, kMaxVirtualDisplayMonitors);
    plan.reason = "ensure " + std::to_string(plan.target_monitors) + " virtual monitor(s)";
    std::string normalized;
    if (!parse_virtual_display_resolution(requested_resolution, normalized)) {
        return plan;
    }
    const size_t separator = normalized.find('x');
    uint32_t width = 0;
    uint32_t height = 0;
    const char* begin = normalized.data();
    const char* end = begin + normalized.size();
    const auto width_result = std::from_chars(begin, begin + separator, width);
    const auto height_result = std::from_chars(begin + separator + 1, end, height);
    if (width_result.ec != std::errc() || width_result.ptr != begin + separator ||
        height_result.ec != std::errc() || height_result.ptr != end) {
        return plan;
    }
    plan.apply_mode = true;
    plan.mode = select_virtual_display_mode(modes, width, height);
    plan.reason += " at " + std::to_string(plan.mode.width) + "x" +
                   std::to_string(plan.mode.height);
    return plan;
}

VirtualDisplayPrepareResult prepare_virtual_display(
    VirtualDisplayPolicy policy, uint32_t requested_monitors,
    const std::string& requested_resolution, VirtualDisplayProvider* provider,
    bool active_display_present) {
    VirtualDisplayPrepareResult result;
    if (policy == VirtualDisplayPolicy::Off) {
        result.detail = "virtual display management is off";
        return result;
    }
    if (provider == nullptr) {
        result.detail = "no virtual display provider is available";
        return result;
    }
    auto lease = DisplayChangeLease::topology(&result.detail);
    if (!lease) return result;
    result.status = provider->status();
    result.plan = plan_virtual_display(policy, requested_monitors, requested_resolution,
                                       provider->modes(), result.status, active_display_present);
    if (result.plan.action != VirtualDisplayAction::Ensure) {
        result.detail = result.plan.reason;
        return result;
    }
    const uint32_t target = result.plan.target_monitors;
    std::string error;
    const bool create_monitors = result.status.active_monitors < target;
    // PnP monitor count does not prove CCD attachment. Reattach detached
    // outputs even when the count is already sufficient or no mode is wanted.
    // Preserve any outputs that predate this automatic preparation.
    if (!provider->set_monitor_count(std::max(target, result.status.active_monitors), &error, lease.get())) {
        result.status = provider->status();
        result.detail = "cannot enable virtual displays: " + error;
        return result;
    }
    result.monitors_applied = create_monitors;
    result.status = provider->status();
    if (result.plan.apply_mode && result.status.active_monitors > 0) {
        if (!provider->select_mode(result.plan.mode, &error, lease.get())) {
            result.detail = "virtual display active with " +
                            std::to_string(result.status.active_monitors) +
                            " monitor(s), but the preferred mode was not applied: " + error;
            return result;
        }
        result.mode_applied = true;
    }
    if (result.status.active_monitors == 0) {
        result.detail = "the provider reported no active virtual monitor after enabling";
        return result;
    }
    result.detail =
        "virtual display ready: " + std::to_string(result.status.active_monitors) + " monitor(s)";
    if (result.plan.apply_mode && result.mode_applied) {
        result.detail += " at " + std::to_string(result.plan.mode.width) + "x" +
                         std::to_string(result.plan.mode.height);
    }
    return result;
}

std::unique_ptr<VirtualDisplayProvider> make_virtual_display_provider(
    VirtualDisplayProviderKind kind, const std::wstring& package_dir) {
    if (kind != VirtualDisplayProviderKind::Usbmmidd) {
        return nullptr;
    }
    return std::make_unique<UsbmmiddProvider>(package_dir);
}

std::wstring default_virtual_display_package_dir() {
    wchar_t buffer[MAX_PATH * 2]{};
    const DWORD size = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
    std::wstring path(buffer, buffer + size);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        path.resize(slash);
    }
    return path + L"\\drivers\\usbmmidd_v2";
}

bool sha256_file_hex(const std::wstring& path, std::string* hex, std::string* error) {
    std::string bytes;
    if (!read_file_bytes(path, &bytes, error)) {
        return false;
    }
    return sha256_bytes_hex(bytes.data(), bytes.size(), hex, error);
}

bool parse_virtual_display_manifest(const std::string& text,
                                    std::vector<VirtualDisplayManifestEntry>* entries,
                                    std::string* error) {
    if (entries == nullptr) {
        if (error != nullptr) {
            *error = "no manifest output";
        }
        return false;
    }
    entries->clear();
    std::set<std::string> seen;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t end = text.find('\n', start);
        std::string line =
            text.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        line = trim_ascii(line);
        if (!line.empty() && line.front() != '#') {
            const size_t space = line.find_first_of(" \t");
            if (space == std::string::npos) {
                if (error != nullptr) {
                    *error = "line '" + line + "' has no path";
                }
                return false;
            }
            const std::string digest = lower_ascii(trim_ascii(line.substr(0, space)));
            if (!is_hex_sha256(digest)) {
                if (error != nullptr) {
                    *error = "line '" + line + "' does not start with a SHA-256";
                }
                return false;
            }
            std::string path = trim_ascii(line.substr(space));
            if (!path.empty() && path.front() == '*') {
                path = trim_ascii(path.substr(1));
            }
            std::string normalized;
            if (!normalize_manifest_path(path, &normalized, error)) {
                return false;
            }
            if (!seen.insert(lower_ascii(normalized)).second) {
                if (error != nullptr) {
                    *error = "duplicate manifest path " + normalized;
                }
                return false;
            }
            entries->push_back({digest, normalized});
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    if (entries->empty()) {
        if (error != nullptr) {
            *error = "the manifest lists no files";
        }
        return false;
    }
    return true;
}

bool verify_authenticode(const std::wstring& path, std::string* error) {
    WINTRUST_FILE_INFO file{};
    file.cbStruct = sizeof(file);
    file.pcwszFilePath = path.c_str();
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &file;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    const LONG status = WinVerifyTrust(nullptr, &action, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &action, &data);
    if (status != ERROR_SUCCESS) {
        if (error != nullptr) {
            char code[16]{};
            std::snprintf(code, sizeof(code), "0x%08lx",
                          static_cast<unsigned long>(status));
            *error = "the Authenticode signature is not trusted (" + std::string(code) + ")";
        }
        return false;
    }
    return true;
}

bool verify_catalog_signature(const std::wstring& path, std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    if (!verify_authenticode(path, error)) {
        return false;
    }
    HCERTSTORE store = nullptr;
    HCRYPTMSG message = nullptr;
    DWORD encoding = 0;
    DWORD content = 0;
    DWORD format = 0;
    const BOOL opened = CryptQueryObject(
        CERT_QUERY_OBJECT_FILE, path.c_str(),
        CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED | CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED,
        CERT_QUERY_FORMAT_FLAG_BINARY, 0, &encoding, &content, &format, &store, &message,
        nullptr);
    if (!opened || store == nullptr || message == nullptr) {
        if (message != nullptr) {
            CryptMsgClose(message);
        }
        if (store != nullptr) {
            CertCloseStore(store, 0);
        }
        if (error != nullptr) {
            *error = "the catalog is not a readable PKCS#7 signature";
        }
        return false;
    }
    bool matches = false;
    std::string reason = "the catalog signer could not be identified";
    DWORD signer_size = 0;
    if (CryptMsgGetParam(message, CMSG_SIGNER_INFO_PARAM, 0, nullptr, &signer_size) &&
        signer_size != 0) {
        std::vector<BYTE> buffer(signer_size);
        if (CryptMsgGetParam(message, CMSG_SIGNER_INFO_PARAM, 0, buffer.data(), &signer_size)) {
            auto* signer = reinterpret_cast<CMSG_SIGNER_INFO*>(buffer.data());
            CERT_INFO info{};
            info.Issuer = signer->Issuer;
            info.SerialNumber = signer->SerialNumber;
            PCCERT_CONTEXT certificate = CertFindCertificateInStore(
                store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, CERT_FIND_SUBJECT_CERT,
                &info, nullptr);
            if (certificate != nullptr) {
                wchar_t name[256]{};
                const DWORD chars =
                    CertGetNameStringW(certificate, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr,
                                       name, static_cast<DWORD>(std::size(name)));
                if (chars > 1 &&
                    _wcsicmp(name, L"Microsoft Windows Hardware Compatibility Publisher") == 0) {
                    matches = true;
                } else if (chars > 1) {
                    reason = "the catalog signer is '" +
                             to_utf8(std::wstring(name, chars - 1)) +
                             "', not the Microsoft Windows Hardware Compatibility Publisher";
                }
                CertFreeCertificateContext(certificate);
            }
        }
    }
    CryptMsgClose(message);
    CertCloseStore(store, 0);
    if (!matches && error != nullptr) {
        *error = reason;
    }
    return matches;
}

VirtualDisplayPackageStatus verify_virtual_display_package(
    const std::wstring& package_dir, std::string* detail, std::string* package_version,
    std::string* package_sha256, VirtualDisplayPackageGuard* guard) {
    if (guard != nullptr) {
        guard->reset();
    }
    if (package_version != nullptr) {
        package_version->clear();
    }
    if (package_sha256 != nullptr) {
        package_sha256->clear();
    }
    std::string reason;
    if (!virtual_display_platform_supported(&reason)) {
        if (detail != nullptr) {
            *detail = reason;
        }
        return VirtualDisplayPackageStatus::Unsupported;
    }
    if (package_dir.empty()) {
        if (detail != nullptr) {
            *detail = "no driver package directory was given";
        }
        return VirtualDisplayPackageStatus::Missing;
    }
    std::vector<HANDLE> locks;
    const VirtualDisplayPackageStatus status =
        verify_package_files(package_dir, detail, package_version, package_sha256,
                             guard != nullptr ? &locks : nullptr);
    if (guard != nullptr && status == VirtualDisplayPackageStatus::Ok) {
        guard->impl_ = std::make_unique<VirtualDisplayPackageGuard::Impl>();
        guard->impl_->handles = std::move(locks);
    }
    return status;
}

namespace {

std::string json_escape(const std::string& text) {
    std::string out;
    for (const unsigned char c : text) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    char escaped[8]{};
                    std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
                    out += escaped;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

bool json_find(const std::string& text, const std::string& key, size_t* value) {
    const std::string quoted = "\"" + key + "\"";
    size_t position = text.find(quoted);
    if (position == std::string::npos) {
        return false;
    }
    position += quoted.size();
    position = text.find(':', position);
    if (position == std::string::npos) {
        return false;
    }
    ++position;
    while (position < text.size() &&
           std::isspace(static_cast<unsigned char>(text[position])) != 0) {
        ++position;
    }
    *value = position;
    return true;
}

bool json_parse_string(const std::string& text, size_t position, std::string* out,
                       std::string* error) {
    if (position >= text.size() || text[position] != '"') {
        if (error != nullptr) {
            *error = "expected a JSON string";
        }
        return false;
    }
    ++position;
    out->clear();
    while (position < text.size()) {
        const char c = text[position++];
        if (c == '"') {
            return true;
        }
        if (c != '\\') {
            out->push_back(c);
            continue;
        }
        if (position >= text.size()) {
            break;
        }
        const char escape = text[position++];
        switch (escape) {
            case '"':
            case '\\':
            case '/':
                out->push_back(escape);
                break;
            case 'b':
                out->push_back('\b');
                break;
            case 'f':
                out->push_back('\f');
                break;
            case 'n':
                out->push_back('\n');
                break;
            case 'r':
                out->push_back('\r');
                break;
            case 't':
                out->push_back('\t');
                break;
            case 'u': {
                if (position + 4 > text.size()) {
                    if (error != nullptr) {
                        *error = "truncated JSON escape";
                    }
                    return false;
                }
                unsigned codepoint = 0;
                for (int i = 0; i < 4; ++i) {
                    const char digit = text[position++];
                    codepoint <<= 4;
                    if (digit >= '0' && digit <= '9') {
                        codepoint |= static_cast<unsigned>(digit - '0');
                    } else if (digit >= 'a' && digit <= 'f') {
                        codepoint |= static_cast<unsigned>(digit - 'a' + 10);
                    } else if (digit >= 'A' && digit <= 'F') {
                        codepoint |= static_cast<unsigned>(digit - 'A' + 10);
                    } else {
                        if (error != nullptr) {
                            *error = "invalid JSON escape";
                        }
                        return false;
                    }
                }
                if (codepoint >= 0xd800 && codepoint <= 0xdfff) {
                    if (error != nullptr) {
                        *error = "surrogate escapes are not supported";
                    }
                    return false;
                }
                if (codepoint < 0x80) {
                    out->push_back(static_cast<char>(codepoint));
                } else if (codepoint < 0x800) {
                    out->push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
                    out->push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
                } else {
                    out->push_back(static_cast<char>(0xe0 | (codepoint >> 12)));
                    out->push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f)));
                    out->push_back(static_cast<char>(0x80 | (codepoint & 0x3f)));
                }
                break;
            }
            default:
                if (error != nullptr) {
                    *error = "invalid JSON escape";
                }
                return false;
        }
    }
    if (error != nullptr) {
        *error = "unterminated JSON string";
    }
    return false;
}

bool json_string_field(const std::string& text, const std::string& key, std::string* out,
                       std::string* error) {
    size_t position = 0;
    if (!json_find(text, key, &position)) {
        if (error != nullptr) {
            *error = "missing " + key;
        }
        return false;
    }
    return json_parse_string(text, position, out, error);
}

bool json_bool_field(const std::string& text, const std::string& key, bool* out,
                     std::string* error) {
    size_t position = 0;
    if (!json_find(text, key, &position)) {
        if (error != nullptr) {
            *error = "missing " + key;
        }
        return false;
    }
    if (text.compare(position, 4, "true") == 0) {
        *out = true;
        return true;
    }
    if (text.compare(position, 5, "false") == 0) {
        *out = false;
        return true;
    }
    if (error != nullptr) {
        *error = key + " is not a boolean";
    }
    return false;
}

bool parse_uint32(const std::wstring& text, uint32_t* value) {
    if (text.empty()) {
        return false;
    }
    std::string ascii;
    ascii.reserve(text.size());
    for (const wchar_t c : text) {
        if (c < 0 || c > 0x7f) {
            return false;
        }
        ascii.push_back(static_cast<char>(c));
    }
    unsigned long long parsed = 0;
    const auto result = std::from_chars(ascii.data(), ascii.data() + ascii.size(), parsed);
    if (result.ec != std::errc() || result.ptr != ascii.data() + ascii.size() ||
        parsed > 0xffffffffull) {
        return false;
    }
    *value = static_cast<uint32_t>(parsed);
    return true;
}

}  // namespace

std::wstring virtual_display_log_path() {
    return program_data_dir() + L"\\chast\\vdisplay.log";
}

std::string virtual_display_log_tail() {
    std::string text;
    if (!virtual_display_state_directory_trusted() ||
        !read_state_text(virtual_display_log_path(), &text)) {
        return {};
    }
    const size_t end = text.find_last_not_of("\r\n");
    if (end == std::string::npos) {
        return {};
    }
    const size_t previous = text.find_last_of('\n', end);
    const size_t start = previous == std::string::npos ? 0 : previous + 1;
    std::string line = text.substr(start, end - start + 1);
    constexpr size_t kMaxTail = 400;
    if (line.size() > kMaxTail) {
        line = line.substr(line.size() - kMaxTail);
    }
    return line;
}

bool read_install_record(VirtualDisplayInstallRecord* record) {
    if (!virtual_display_state_directory_trusted()) {
        return false;
    }
    std::string text;
    if (!read_state_text(virtual_display_state_path(), &text)) {
        return false;
    }
    std::string error;
    return parse_virtual_display_install_json(text, record, &error);
}

bool harden_virtual_display_state_directory(std::string* error) {
    if (!harden_machine_state_directory(virtual_display_state_directory(), error)) return false;
    if (!virtual_display_state_directory_trusted()) {
        if (error != nullptr) {
            *error = "the state directory still grants write access to another account";
        }
        return false;
    }
    return true;
}

bool virtual_display_state_directory_trusted() {
    return machine_state_directory_trusted(virtual_display_state_directory(), nullptr);
}

bool write_install_record(const VirtualDisplayInstallRecord& record, std::string* error) {
    if (!virtual_display_state_directory_trusted()) {
        if (error != nullptr) {
            *error = "the virtual display state directory is not secured";
        }
        return false;
    }
    const std::wstring path = virtual_display_state_path();
    std::wstring temporary;
    HANDLE file = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 16 && file == INVALID_HANDLE_VALUE; ++attempt) {
        unsigned char random[8]{};
        if (BCryptGenRandom(nullptr, random, sizeof(random),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
            break;
        }
        static constexpr wchar_t kHex[] = L"0123456789abcdef";
        std::wstring suffix = L".tmp-";
        for (const unsigned char byte : random) {
            suffix.push_back(kHex[byte >> 4]);
            suffix.push_back(kHex[byte & 0x0f]);
        }
        temporary = path + suffix;
        file = CreateFileW(temporary.c_str(),
                           GENERIC_WRITE | READ_CONTROL | WRITE_DAC | WRITE_OWNER,
                           FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
        if (file == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS) {
            break;
        }
    }
    if (file == INVALID_HANDLE_VALUE) {
        if (error != nullptr) {
            *error = "cannot create a temporary record next to " + to_utf8(path) + " (error " +
                     std::to_string(GetLastError()) + ")";
        }
        return false;
    }
    const std::string text = virtual_display_install_json(record);
    DWORD written = 0;
    bool ok = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) &&
              written == text.size() && FlushFileBuffers(file) != FALSE;
    std::string acl_error;
    if (ok) {
        ok = set_handle_security(file, false, &acl_error);
    }
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(temporary.c_str());
        if (error != nullptr) {
            *error = acl_error.empty() ? "cannot write the install record" : acl_error;
        }
        return false;
    }
    // A reparse point at the record path would redirect the replace; remove
    // the link itself before moving the protected file into place.
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        DeleteFileW(path.c_str());
    }
    if (!MoveFileExW(temporary.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        if (error != nullptr) {
            *error = "cannot replace " + to_utf8(path) + " (error " +
                     std::to_string(GetLastError()) + ")";
        }
        return false;
    }
    std::string check;
    if (!read_state_text(path, &check)) {
        if (error != nullptr) {
            *error = "the install record is not trusted after the replace";
        }
        return false;
    }
    return true;
}

std::string virtual_display_install_json(const VirtualDisplayInstallRecord& record) {
    std::string json = "{\n";
    json += "  \"provider\": \"" + json_escape(record.provider) + "\",\n";
    json += "  \"package_version\": \"" + json_escape(record.package_version) + "\",\n";
    json += "  \"package_sha256\": \"" + json_escape(record.package_sha256) + "\",\n";
    json += "  \"installed_at\": \"" + json_escape(record.installed_at) + "\",\n";
    json += "  \"transaction_id\": \"" + json_escape(record.transaction_id) + "\",\n";
    json += std::string("  \"owned\": ") + (record.owned ? "true" : "false") + ",\n";
    json += "  \"last_error\": \"" + json_escape(record.last_error) + "\"\n";
    json += "}\n";
    return json;
}

bool parse_virtual_display_install_json(const std::string& text,
                                        VirtualDisplayInstallRecord* record,
                                        std::string* error) {
    if (record == nullptr) {
        if (error != nullptr) {
            *error = "no install record output";
        }
        return false;
    }
    if (text.find('{') == std::string::npos || text.find('}') == std::string::npos) {
        if (error != nullptr) {
            *error = "the install record is not a JSON object";
        }
        return false;
    }
    VirtualDisplayInstallRecord parsed;
    if (!json_string_field(text, "provider", &parsed.provider, error) ||
        !json_string_field(text, "package_version", &parsed.package_version, error) ||
        !json_string_field(text, "package_sha256", &parsed.package_sha256, error) ||
        !json_string_field(text, "installed_at", &parsed.installed_at, error) ||
        !json_bool_field(text, "owned", &parsed.owned, error) ||
        !json_string_field(text, "last_error", &parsed.last_error, error)) {
        return false;
    }
    size_t transaction_position = 0;
    if (json_find(text, "transaction_id", &transaction_position) &&
        !json_parse_string(text, transaction_position, &parsed.transaction_id, error)) return false;
    *record = std::move(parsed);
    return true;
}

bool commit_virtual_display_install_transaction(bool previous_present,
    const std::string& previous_json, const std::string& resulting_json, std::string* error) {
    const auto fail = [error](const std::string& message) {
        if (error) *error = message;
        return false;
    };
    if (!virtual_display_state_directory_trusted())
        return fail("the virtual display state directory is not secured");

    VirtualDisplayInstallRecord resulting;
    std::string parse_error;
    if (!parse_virtual_display_install_json(resulting_json, &resulting, &parse_error) ||
        !resulting.owned || resulting.transaction_id.empty() ||
        virtual_display_install_json(resulting) != resulting_json)
        return fail("the durable install ownership result is invalid");
    VirtualDisplayInstallRecord previous;
    if (previous_present && (!parse_virtual_display_install_json(previous_json, &previous, &parse_error) ||
        virtual_display_install_json(previous) != previous_json))
        return fail("the durable prior install record is invalid");
    if (!previous_present && !previous_json.empty())
        return fail("the durable prior install state is inconsistent");

    const auto path = virtual_display_state_path();
    const DWORD attributes = GetFileAttributesW(path.c_str());
    bool current_present = attributes != INVALID_FILE_ATTRIBUTES;
    if (!current_present) {
        const DWORD code = GetLastError();
        if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND)
            return fail("cannot inspect the current virtual display install record");
    } else if (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
        return fail("the current virtual display install record is not a regular file");
    }

    VirtualDisplayInstallRecord current;
    std::string current_json;
    if (current_present) {
        if (!read_install_record(&current))
            return fail("the current virtual display install record is unreadable or invalid");
        current_json = virtual_display_install_json(current);
        if (current_json == resulting_json) {
            if (error) error->clear();
            return true; // The helper may have committed before recovery took over.
        }
    }
    if (current_present != previous_present ||
        (previous_present && current_json != previous_json))
        return fail("the install record changed during driver recovery; refusing to overwrite it");
    if (!write_install_record(resulting, error)) return false;
    if (error) error->clear();
    return true;
}

std::string virtual_display_timestamp_utc() {
    SYSTEMTIME time{};
    GetSystemTime(&time);
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
                  time.wSecond);
    return buffer;
}

namespace {

std::string coordinator_luid_text(LUID value) {
    return std::to_string(static_cast<uint32_t>(value.HighPart)) + ":" +
        std::to_string(value.LowPart);
}

std::string coordinator_hash_text(const uint8_t* bytes, size_t size) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        result.push_back(digits[bytes[i] >> 4]);
        result.push_back(digits[bytes[i] & 0x0f]);
    }
    return result;
}

const char* coordinator_kind_name(DisplayRecoveryKind kind) {
    switch (kind) {
    case DisplayRecoveryKind::Topology: return "topology";
    case DisplayRecoveryKind::PersistentMode: return "persistent-mode";
    }
    return "unknown";
}

const char* coordinator_disposition_name(DisplayRecoveryCoordinatorDisposition disposition) {
    switch (disposition) {
    case DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget: return "restore-to-selected-target";
    case DisplayRecoveryCoordinatorDisposition::PreserveObservedValue: return "preserve-observed-value";
    }
    return "unknown";
}

const char* coordinator_action_name(DisplayRecoveryCoordinatorActionKind kind) {
    switch (kind) {
    case DisplayRecoveryCoordinatorActionKind::EnsureOriginalAdapters: return "ensure-original-adapters";
    case DisplayRecoveryCoordinatorActionKind::RecreateExactOutputs: return "recreate-exact-outputs";
    case DisplayRecoveryCoordinatorActionKind::RestoreLayout: return "restore-layout";
    case DisplayRecoveryCoordinatorActionKind::RestoreRuntimeMode: return "restore-runtime-mode";
    case DisplayRecoveryCoordinatorActionKind::RestoreSavedMode: return "restore-saved-mode";
    case DisplayRecoveryCoordinatorActionKind::VerifyLayout: return "verify-layout";
    case DisplayRecoveryCoordinatorActionKind::VerifyRuntimeMode: return "verify-runtime-mode";
    case DisplayRecoveryCoordinatorActionKind::VerifySavedMode: return "verify-saved-mode";
    }
    return "unknown";
}

void log_recovery_coordinator_review(const DisplayRecoveryCoordinatorReview& review,
    const std::function<void(const std::string&)>& log) {
    const auto& plan = review.plan;
    log("recovery plan review: read-only; no device or display settings were changed");
    log("recovery plan operation=" + plan.operation_id + " decision=" + plan.decision_id +
        " source_decision=" + plan.source_decision_id);
    log("recovery plan claimed_actor_sid_untrusted=" + plan.claimed_administrator_sid +
        " claimed_time_untrusted=" + plan.claimed_approved_at_utc);

    DisplayUninstallTopology layout;
    std::string error;
    if (!decode_display_uninstall_topology(plan.target_layout, layout, &error)) {
        log("recovery plan review failed to decode its validated target layout: " + error);
        return;
    }
    log("target layout: paths=" + std::to_string(layout.layout.paths.size()) +
        " modes=" + std::to_string(layout.layout.modes.size()) +
        " owner_sid=" + layout.desktop.owner_sid +
        " session=" + std::to_string(layout.desktop.session_id) +
        " boot_id=" + std::to_string(layout.desktop.boot_id));
    for (size_t i = 0; i < layout.layout.paths.size(); ++i) {
        const auto& path = layout.layout.paths[i];
        const std::string interface_name = i < layout.interfaces.size() ? to_utf8(layout.interfaces[i]) : "";
        const std::string instance_name = i < layout.instances.size() ? to_utf8(layout.instances[i]) : "";
        log("target path[" + std::to_string(i) + "] source_adapter=" + coordinator_luid_text(path.sourceInfo.adapterId) +
            " source_id=" + std::to_string(path.sourceInfo.id) +
            " source_mode_index=" + std::to_string(path.sourceInfo.modeInfoIdx) +
            " target_adapter=" + coordinator_luid_text(path.targetInfo.adapterId) +
            " target_id=" + std::to_string(path.targetInfo.id) +
            " target_mode_index=" + std::to_string(path.targetInfo.modeInfoIdx) +
            " refresh=" + std::to_string(path.targetInfo.refreshRate.Numerator) + "/" +
                std::to_string(path.targetInfo.refreshRate.Denominator) +
            " flags=" + std::to_string(path.flags) +
            " monitor_interface=" + interface_name + " monitor_instance=" + instance_name);
    }
    for (size_t i = 0; i < layout.layout.modes.size(); ++i) {
        const auto& mode = layout.layout.modes[i];
        std::string line = "target mode[" + std::to_string(i) + "] type=" +
            std::to_string(static_cast<uint32_t>(mode.infoType)) + " id=" + std::to_string(mode.id) +
            " adapter=" + coordinator_luid_text(mode.adapterId);
        if (mode.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            line += " width=" + std::to_string(mode.sourceMode.width) +
                " height=" + std::to_string(mode.sourceMode.height) +
                " pixel_format=" + std::to_string(static_cast<uint32_t>(mode.sourceMode.pixelFormat)) +
                " position=" + std::to_string(mode.sourceMode.position.x) + "," +
                    std::to_string(mode.sourceMode.position.y);
        } else if (mode.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
            const auto& signal = mode.targetMode.targetVideoSignalInfo;
            line += " active=" + std::to_string(signal.activeSize.cx) + "x" +
                std::to_string(signal.activeSize.cy) + " total=" +
                std::to_string(signal.totalSize.cx) + "x" + std::to_string(signal.totalSize.cy) +
                " pixel_rate=" + std::to_string(signal.pixelRate) +
                " refresh=" + std::to_string(signal.vSyncFreq.Numerator) + "/" +
                    std::to_string(signal.vSyncFreq.Denominator);
        }
        log(line);
    }

    for (size_t i = 0; i < plan.sources.size(); ++i) {
        const auto& source = plan.sources[i];
        const auto& binding = source.binding;
        const auto& reference = binding.recovery;
        log("source[" + std::to_string(i) + "] kind=" + coordinator_kind_name(reference.identity.kind) +
            " transaction=" + reference.identity.transaction_id +
            " disposition=" + coordinator_disposition_name(source.disposition) +
            " original_decision=" + binding.authorization.decision_id +
            " original_actor_sid=" + binding.authorization.actor_sid +
            " original_decision_time=" + binding.authorization.acknowledged_at +
            " compensation_sequence=" + std::to_string(binding.compensation_sequence) +
            " boot_id=" + std::to_string(reference.identity.context.boot_id) +
            " session=" + std::to_string(reference.identity.context.session_id) +
            " file_volume=" + std::to_string(reference.volume) +
            " file_index=" + std::to_string(reference.file_index_high) + ":" +
                std::to_string(reference.file_index_low) +
            " prefix_bytes=" + std::to_string(reference.prefix_bytes) +
            " prefix_sequence=" + std::to_string(reference.sequence) +
            " prefix_sha256=" + coordinator_hash_text(reference.prefix_sha256.data(), reference.prefix_sha256.size()));
        if (reference.identity.kind == DisplayRecoveryKind::PersistentMode) {
            log("source[" + std::to_string(i) + "] selected_output=" + std::to_string(source.output_index) +
                " adapter=" + coordinator_luid_text(source.target_adapter) +
                " target_id=" + std::to_string(source.target_id) +
                " monitor_interface=" + to_utf8(source.monitor_interface) +
                " monitor_instance=" + to_utf8(source.monitor_instance));
        }
    }
    for (size_t i = 0; i < plan.mode_targets.size(); ++i) {
        const auto& target = plan.mode_targets[i];
        const auto& value = target.value;
        log("mode target[" + std::to_string(i) + "] plane=" +
            std::string(target.plane == 0 ? "runtime" : "saved-registry") +
            " output=" + std::to_string(target.output_index) +
            " adapter=" + coordinator_luid_text(target.target_adapter) +
            " target_id=" + std::to_string(target.target_id) +
            " monitor_interface=" + to_utf8(target.monitor_interface) +
            " monitor_instance=" + to_utf8(target.monitor_instance) +
            " fields=" + std::to_string(value.fields) +
            " size=" + std::to_string(value.width) + "x" + std::to_string(value.height) +
            " refresh_hz=" + std::to_string(value.refresh_hz) +
            " bits_per_pixel=" + std::to_string(value.bits_per_pixel) +
            " position=" + std::to_string(value.position_x) + "," + std::to_string(value.position_y) +
            " orientation=" + std::to_string(value.orientation) +
            " display_flags=" + std::to_string(value.display_flags) +
            " fixed_output=" + std::to_string(value.fixed_output));
    }
    for (const auto& action : plan.actions) {
        std::string predecessors;
        for (const auto id : action.predecessors) {
            if (!predecessors.empty()) predecessors += ",";
            predecessors += std::to_string(id);
        }
        log("action[" + std::to_string(action.id) + "] kind=" + coordinator_action_name(action.kind) +
            " source_index=" + std::to_string(action.source_index) +
            " mode_target_index=" + std::to_string(action.mode_target_index) +
            " predecessors=" + (predecessors.empty() ? "none" : predecessors) +
            " target_sha256=" + coordinator_hash_text(action.target_sha256.data(), action.target_sha256.size()));
    }
    log("recovery plan canonical_sha256=" + review.canonical_plan_sha256_hex +
        "; approve only after reviewing every target and action above; this hash is required by approve-recovery-plan --sha256");
}

bool discover_active_recovery_transaction(const std::wstring& path, DisplayRecoveryKind kind,
    std::string& transaction_id, std::string* error) {
    transaction_id.clear();
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            if (error) error->clear();
            return true;
        }
        if (error) *error = "cannot inspect a fixed per-user display recovery journal";
        return false;
    }
    HANDLE file = open_display_topology_store(path, error);
    if (file == INVALID_HANDLE_VALUE) return false;
    DisplayRecoveryReference reference;
    const bool captured = capture_display_recovery_reference(file, path, kind, reference, error);
    CloseHandle(file);
    if (!captured) return false;
    transaction_id = reference.identity.transaction_id;
    return true;
}

bool parse_coordinator_disposition(const std::string& text,
    DisplayRecoveryCoordinatorDisposition& disposition) {
    if (text == "restore") {
        disposition = DisplayRecoveryCoordinatorDisposition::RestoreToSelectedTarget;
        return true;
    }
    if (text == "preserve") {
        disposition = DisplayRecoveryCoordinatorDisposition::PreserveObservedValue;
        return true;
    }
    return false;
}

int create_recovery_plan_command(const VdisplayCommand& command,
    const std::function<void(const std::string&)>& log) {
    if (!process_elevated()) {
        log("administrator privileges are required to create a coordinated recovery plan");
        return kVdisplayExitUsage;
    }
    std::string error;
    DisplayDriverRecoverySelection selection;
    if (!discover_active_recovery_transaction(display_topology_store_path(), DisplayRecoveryKind::Topology,
            selection.topology_transaction_id, &error) ||
        !discover_active_recovery_transaction(display_persistent_mode_store_path(), DisplayRecoveryKind::PersistentMode,
            selection.persistent_mode_transaction_id, &error)) {
        log("recovery plan source discovery failed without changing source journals or devices: " + error);
        return kVdisplayExitInstall;
    }
    if (selection.topology_transaction_id.empty() && selection.persistent_mode_transaction_id.empty()) {
        log("recovery plan creation requires at least one active identified topology or CPM1 journal");
        return kVdisplayExitInstall;
    }
    const bool has_topology = !selection.topology_transaction_id.empty();
    const bool has_mode = !selection.persistent_mode_transaction_id.empty();
    DisplayRecoveryCoordinatorDisposition topology_disposition{};
    DisplayRecoveryCoordinatorDisposition mode_disposition{};
    if (has_topology != !command.recovery_plan_topology_disposition.empty() ||
        (has_topology && !parse_coordinator_disposition(command.recovery_plan_topology_disposition,
            topology_disposition))) {
        log("specify exactly one --topology-disposition restore|preserve when a topology journal is pending");
        return kVdisplayExitUsage;
    }
    if (has_mode != !command.recovery_plan_mode_disposition.empty() ||
        (has_mode && !parse_coordinator_disposition(command.recovery_plan_mode_disposition, mode_disposition)) ||
        (has_mode && (command.recovery_plan_runtime_target.empty() || command.recovery_plan_saved_target.empty())) ||
        (!has_mode && (!command.recovery_plan_runtime_target.empty() || !command.recovery_plan_saved_target.empty()))) {
        log("a pending CPM1 journal requires --mode-disposition plus explicit --runtime-target and --saved-target; do not infer saved mode from CCD");
        return kVdisplayExitUsage;
    }

    auto reservation = DisplayDriverRecoveryReservation::prepare(command.operation_id, selection, &error);
    if (!reservation) {
        log("coordinated recovery reservation failed without device changes: " + error);
        return kVdisplayExitInstall;
    }
    DisplayRecoveryCoordinatorPlanRequest request;
    if (command.recovery_plan_layout_target == "baseline") {
        request.target_layout = reservation->lifecycle().restore_baseline.topology;
    } else if (command.recovery_plan_layout_target == "current") {
        if (!capture_display_uninstall_topology(request.target_layout, &error)) {
            log("cannot capture the explicitly selected current layout: " + error);
            return kVdisplayExitInstall;
        }
        DisplayUninstallTopology baseline, current;
        if (!decode_display_uninstall_topology(reservation->lifecycle().restore_baseline.topology, baseline, &error) ||
            !decode_display_uninstall_topology(request.target_layout, current, &error)) {
            log("current layout is not bound to the uninstall session and boot: " + error);
            return kVdisplayExitInstall;
        }
        if (current.desktop != baseline.desktop) {
            log("current layout belongs to a different uninstall session or boot; refusing plan creation");
            return kVdisplayExitInstall;
        }
        if (!display_uninstall_desktop_ready(current.desktop, &error)) {
            log("current layout is not from a ready interactive desktop: " + error);
            return kVdisplayExitInstall;
        }
    } else {
        log("unsupported explicit layout target");
        return kVdisplayExitUsage;
    }
    if (has_topology) {
        DisplayRecoveryCoordinatorSourceChoice choice;
        choice.kind = DisplayRecoveryKind::Topology;
        choice.transaction_id = selection.topology_transaction_id;
        choice.disposition = topology_disposition;
        request.sources.push_back(std::move(choice));
    }
    if (has_mode) {
        DisplayRecoveryCoordinatorSourceChoice choice;
        choice.kind = DisplayRecoveryKind::PersistentMode;
        choice.transaction_id = selection.persistent_mode_transaction_id;
        choice.disposition = mode_disposition;
        request.sources.push_back(std::move(choice));

        DisplayDriverRecoveryPersistentModeObservation observed;
        if (!reservation->observe_selected_persistent_mode(observed, &error)) {
            log("cannot obtain both reservation-bound CPM1 mode planes: " + error);
            return kVdisplayExitInstall;
        }
        const auto mode_target = [&](const std::string& selected, uint32_t plane,
            PersistentModeSemanticValue& value) {
            if (selected == "original") value = observed.semantics.original[plane];
            else if (selected == "current") value = observed.observed.planes[plane];
            else return false;
            return true;
        };
        PersistentModeSemanticValue runtime, saved;
        if (!mode_target(command.recovery_plan_runtime_target, 0, runtime) ||
            !mode_target(command.recovery_plan_saved_target, 1, saved)) {
            log("mode targets must be selected independently as original or current");
            return kVdisplayExitUsage;
        }
        request.mode_targets.push_back({selection.persistent_mode_transaction_id, 0, runtime});
        request.mode_targets.push_back({selection.persistent_mode_transaction_id, 1, saved});
    }

    DisplayRecoveryCoordinatorPlan plan;
    HANDLE store = publish_display_recovery_coordinator_plan(*reservation, request, plan, &error);
    if (store == INVALID_HANDLE_VALUE) {
        log("coordinated plan was not published; all source transactions remain pending: " + error);
        return kVdisplayExitInstall;
    }
    DisplayRecoveryCoordinatorReview review;
    const bool reviewed = review_display_recovery_coordinator_plan(*reservation, store, review, &error);
    CloseHandle(store);
    if (!reviewed) {
        log("coordinated plan was published and remains pending, but immediate read-only review failed: " + error);
        return kVdisplayExitInstall;
    }
    log_recovery_coordinator_review(review, log);
    log("coordinated plan is pending explicit review and approval; no recovery action was executed");
    return kVdisplayExitOk;
}

} // namespace

VdisplayCommand parse_vdisplay_command(const std::vector<std::wstring>& args) {
    VdisplayCommand command;
    if (args.empty()) {
        command.error = "missing vdisplay action";
        return command;
    }
    // --log is pulled out first so a usage error still reaches the log the
    // caller asked for instead of the default under %ProgramData%.
    std::vector<std::wstring> rest;
    for (size_t index = 0; index < args.size(); ++index) {
        if (args[index] == L"--log" && index + 1 < args.size()) {
            command.log_path = args[++index];
        } else {
            rest.push_back(args[index]);
        }
    }
    if (rest.empty()) {
        command.error = "missing vdisplay action";
        return command;
    }
    const std::wstring& action = rest.front();
    if (action == L"install") {
        command.action = VdisplayAction::Install;
    } else if (action == L"uninstall") {
        command.action = VdisplayAction::Uninstall;
    } else if (action == L"set-count") {
        command.action = VdisplayAction::SetCount;
    } else if (action == L"status") {
        command.action = VdisplayAction::Status;
    } else if (action == L"recover") {
        command.action = VdisplayAction::Recover;
    } else if (action == L"compensate") {
        command.action = VdisplayAction::Compensate;
    } else if (action == L"finalize-compensation") {
        command.action = VdisplayAction::FinalizeCompensation;
    } else if (action == L"create-recovery-plan") {
        command.action = VdisplayAction::CreateRecoveryPlan;
    } else if (action == L"review-recovery-plan") {
        command.action = VdisplayAction::ReviewRecoveryPlan;
    } else if (action == L"approve-recovery-plan") {
        command.action = VdisplayAction::ApproveRecoveryPlan;
    } else if (action == L"verify-recovery-plan") {
        command.action = VdisplayAction::VerifyRecoveryPlan;
    } else if (action == L"execute-recovery-plan") {
        command.action = VdisplayAction::ExecuteRecoveryPlan;
    } else {
        command.error = "unknown vdisplay action; use install, uninstall, set-count, status, recover, compensate, finalize-compensation, create-recovery-plan, review-recovery-plan, approve-recovery-plan, verify-recovery-plan or execute-recovery-plan";
        return command;
    }
    bool count_seen = false;
    bool package_seen = false;
    bool recovery_plan_hash_seen = false;
    bool recovery_plan_layout_seen = false;
    bool recovery_plan_topology_disposition_seen = false;
    bool recovery_plan_mode_disposition_seen = false;
    bool recovery_plan_runtime_target_seen = false;
    bool recovery_plan_saved_target_seen = false;
    for (size_t index = 1; index < rest.size(); ++index) {
        const std::wstring& argument = rest[index];
        if ((command.action == VdisplayAction::Compensate || command.action == VdisplayAction::FinalizeCompensation ||
             command.action == VdisplayAction::CreateRecoveryPlan) &&
            argument == L"--operation" && index + 1 < rest.size()) {
            const auto& id = rest[++index];
            if (!command.operation_id.empty() || id.size() != 32 || !std::all_of(id.begin(), id.end(), [](wchar_t c) {
                    return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f');
                })) {
                command.error = "specify exactly one operation ID as 32 lowercase hexadecimal digits";
                return command;
            }
            for (const auto c : id) command.operation_id.push_back(static_cast<char>(c));
        } else if (command.action == VdisplayAction::Compensate && argument == L"--approve-rollback") {
            if (command.approve_rollback) {
                command.error = "rollback approval may be specified only once"; return command;
            }
            command.approve_rollback = true;
        } else if (command.action == VdisplayAction::ApproveRecoveryPlan && argument == L"--sha256" &&
                   index + 1 < rest.size()) {
            const auto& hash = rest[++index];
            if (recovery_plan_hash_seen || hash.size() != 64 || !std::all_of(hash.begin(), hash.end(), [](wchar_t c) {
                    return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f');
                })) {
                command.error = "approve-recovery-plan requires one full SHA-256 as 64 lowercase hexadecimal digits";
                return command;
            }
            recovery_plan_hash_seen = true;
            command.recovery_plan_sha256.reserve(64);
            for (const auto c : hash) command.recovery_plan_sha256.push_back(static_cast<char>(c));
        } else if (command.action == VdisplayAction::CreateRecoveryPlan &&
                   argument == L"--layout-target" && index + 1 < rest.size()) {
            const auto& value = rest[++index];
            if (recovery_plan_layout_seen || (value != L"baseline" && value != L"current")) {
                command.error = "create-recovery-plan --layout-target must be baseline or current, once";
                return command;
            }
            recovery_plan_layout_seen = true;
            for (const wchar_t c : value) command.recovery_plan_layout_target.push_back(static_cast<char>(c));
        } else if (command.action == VdisplayAction::CreateRecoveryPlan &&
                   argument == L"--topology-disposition" && index + 1 < rest.size()) {
            const auto& value = rest[++index];
            if (recovery_plan_topology_disposition_seen || (value != L"restore" && value != L"preserve")) {
                command.error = "create-recovery-plan --topology-disposition must be restore or preserve, once";
                return command;
            }
            recovery_plan_topology_disposition_seen = true;
            for (const wchar_t c : value) command.recovery_plan_topology_disposition.push_back(static_cast<char>(c));
        } else if (command.action == VdisplayAction::CreateRecoveryPlan &&
                   argument == L"--mode-disposition" && index + 1 < rest.size()) {
            const auto& value = rest[++index];
            if (recovery_plan_mode_disposition_seen || (value != L"restore" && value != L"preserve")) {
                command.error = "create-recovery-plan --mode-disposition must be restore or preserve, once";
                return command;
            }
            recovery_plan_mode_disposition_seen = true;
            for (const wchar_t c : value) command.recovery_plan_mode_disposition.push_back(static_cast<char>(c));
        } else if (command.action == VdisplayAction::CreateRecoveryPlan &&
                   argument == L"--runtime-target" && index + 1 < rest.size()) {
            const auto& value = rest[++index];
            if (recovery_plan_runtime_target_seen || (value != L"original" && value != L"current")) {
                command.error = "create-recovery-plan --runtime-target must be original or current, once";
                return command;
            }
            recovery_plan_runtime_target_seen = true;
            for (const wchar_t c : value) command.recovery_plan_runtime_target.push_back(static_cast<char>(c));
        } else if (command.action == VdisplayAction::CreateRecoveryPlan &&
                   argument == L"--saved-target" && index + 1 < rest.size()) {
            const auto& value = rest[++index];
            if (recovery_plan_saved_target_seen || (value != L"original" && value != L"current")) {
                command.error = "create-recovery-plan --saved-target must be original or current, once";
                return command;
            }
            recovery_plan_saved_target_seen = true;
            for (const wchar_t c : value) command.recovery_plan_saved_target.push_back(static_cast<char>(c));
        } else if (command.action == VdisplayAction::Recover &&
            argument == L"--acknowledge-unchanged-install") {
            if (command.acknowledge_unchanged_install) {
                command.error = "the recovery acknowledgment option may be specified only once";
                return command;
            }
            command.acknowledge_unchanged_install = true;
        } else if (command.action == VdisplayAction::Recover &&
                   argument == L"--acknowledge-abandoned-uninstall") {
            if (command.acknowledge_abandoned_uninstall) {
                command.error = "the uninstall recovery acknowledgment option may be specified only once";
                return command;
            }
            command.acknowledge_abandoned_uninstall = true;
        } else if (argument == L"--package" && index + 1 < rest.size()) {
            command.package_dir = rest[++index];
            package_seen = true;
        } else if (argument == L"--count" && index + 1 < rest.size()) {
            if (!parse_uint32(rest[++index], &command.count)) {
                command.error = "--count must be an integer from 0 to 4";
                return command;
            }
            count_seen = true;
        } else if (command.action == VdisplayAction::SetCount && !count_seen &&
                   !argument.empty() && argument.front() != L'-' &&
                   parse_uint32(argument, &command.count)) {
            count_seen = true;
        } else {
            command.error = "unexpected vdisplay argument";
            return command;
        }
    }
    if (command.action == VdisplayAction::Install) {
        if (!package_seen || command.package_dir.empty()) {
            command.error = "install requires --package <directory>";
            return command;
        }
        if (!count_seen) {
            command.count = 1;
        }
        if (command.count == 0 || command.count > kMaxVirtualDisplayMonitors) {
            command.error = "install --count must be from 1 to 4";
            return command;
        }
    } else if (command.action == VdisplayAction::SetCount) {
        if (!count_seen) {
            command.error = "set-count needs a count from 0 to 4";
            return command;
        }
        if (command.count > kMaxVirtualDisplayMonitors) {
            command.error = "set-count must be from 0 to 4";
            return command;
        }
    } else if (package_seen || count_seen) {
        command.error = "this vdisplay action takes neither --package nor --count";
        return command;
    }
    if (command.acknowledge_unchanged_install && command.acknowledge_abandoned_uninstall) {
        command.error = "choose only one explicit recovery acknowledgment per invocation";
        return command;
    }
    if ((command.action == VdisplayAction::Compensate || command.action == VdisplayAction::FinalizeCompensation) &&
        (command.operation_id.empty() || (command.action == VdisplayAction::Compensate && !command.approve_rollback)))
        command.error = "compensate requires --operation <id> --approve-rollback; finalize-compensation requires --operation <id>";
    if (command.action == VdisplayAction::CreateRecoveryPlan &&
        (command.operation_id.empty() || !recovery_plan_layout_seen))
        command.error = "create-recovery-plan requires --operation <id> and --layout-target baseline|current";
    if (command.action == VdisplayAction::ApproveRecoveryPlan && !recovery_plan_hash_seen)
        command.error = "approve-recovery-plan requires --sha256 <64 lowercase hexadecimal digits>";
    return command;
}

int finish_virtual_display_install(VirtualDisplayProvider& provider,
                                   VirtualDisplayInstallRecord record, uint32_t count,
                                   std::string* error, const DisplayChangeLease* owner) {
    std::string failure;
    record.last_error.clear();
    if (!write_install_record(record, &failure)) {
        if (error != nullptr) {
            *error = "cannot persist driver ownership: " + failure;
        }
        return kVdisplayExitInstall;
    }
    if (!provider.set_monitor_count(count, &failure, owner)) {
        record.last_error = failure;
        std::string save_error;
        if (!write_install_record(record, &save_error)) {
            failure += "; cannot save activation error: " + save_error;
        }
        if (error != nullptr) {
            *error = "monitor count failed after install: " + failure;
        }
        return kVdisplayExitNoDevice;
    }
    return kVdisplayExitOk;
}

int run_vdisplay_command(const std::vector<std::wstring>& args) {
    VdisplayCommand command = parse_vdisplay_command(args);
    const std::wstring log_path =
        command.log_path.empty() ? virtual_display_log_path() : command.log_path;
    const auto log = [&log_path](const std::string& line) { append_log(log_path, line); };
    if (!command.error.empty()) {
        log("usage: " + command.error);
        return kVdisplayExitUsage;
    }
    std::string platform_reason;
    if (!virtual_display_platform_supported(&platform_reason)) {
        log("unsupported: " + platform_reason);
        return kVdisplayExitUnsupported;
    }
    if (command.action == VdisplayAction::Install) {
        // The tray hides install on a conflict, but the installer and direct
        // CLI calls reach this path; never stack a second virtual driver.
        const VirtualDisplayProbe probe = probe_virtual_display();
        if (!probe.scan_error.empty()) {
            log("install refused: " + probe.scan_error);
            return kVdisplayExitInstall;
        }
        if (!probe.conflicting_driver.empty()) {
            log("install refused: another virtual display driver is present: " +
                probe.conflicting_driver);
            return kVdisplayExitUnsupported;
        }
    }
    if (command.action == VdisplayAction::Status) {
        const VirtualDisplayStatus status =
            classify_virtual_display_probe(probe_virtual_display());
        log(std::string("status state=") + virtual_display_state_name(status.state) +
            " provider=" + virtual_display_provider_name(status.provider) +
            " active=" + std::to_string(status.active_monitors) +
            " max=" + std::to_string(status.max_monitors) + " detail=" + status.detail);
        std::string pending;
        if (!display_driver_disk_idle(&pending)) log(pending);
        pending.clear();
        if (display_recovery_store_pending(&pending)) log(pending);
        else if (!pending.empty()) log(pending);
        return kVdisplayExitOk;
    }
    if (command.action == VdisplayAction::CreateRecoveryPlan)
        return create_recovery_plan_command(command, log);
    if (command.action == VdisplayAction::ReviewRecoveryPlan) {
        if (!process_elevated()) {
            log("administrator privileges are required to review the pending coordinated recovery plan");
            return kVdisplayExitUsage;
        }
        DisplayRecoveryCoordinatorReview review;
        std::string error;
        if (!review_pending_display_recovery_coordinator_plan(review, &error)) {
            log("recovery plan review failed without changing coordinator or device state: " + error);
            return kVdisplayExitInstall;
        }
        log_recovery_coordinator_review(review, log);
        return kVdisplayExitOk;
    }
    if (command.action == VdisplayAction::ApproveRecoveryPlan) {
        if (!process_elevated()) {
            log("administrator privileges are required to approve the pending coordinated recovery plan");
            return kVdisplayExitUsage;
        }
        DisplayRecoveryCoordinatorApproval approval;
        std::string error;
        if (!approve_pending_display_recovery_coordinator_plan(command.recovery_plan_sha256, approval, &error)) {
            log("coordinated recovery approval was not recorded: " + error);
            return kVdisplayExitInstall;
        }
        log("coordinated recovery plan explicitly approved: operation=" + approval.operation_id +
            " decision=" + approval.decision_id + " actor_sid=" + approval.administrator_sid +
            " approved_at=" + approval.approved_at_utc +
            " canonical_sha256=" + command.recovery_plan_sha256 +
            "; this approval does not execute recovery actions");
        return kVdisplayExitOk;
    }
    if (command.action == VdisplayAction::VerifyRecoveryPlan) {
        if (!process_elevated()) {
            log("administrator privileges are required to verify the approved coordinated recovery plan");
            return kVdisplayExitUsage;
        }
        DisplayRecoveryCoordinatorVerificationResult result;
        std::string error;
        if (!verify_pending_display_recovery_coordinator_plan_readonly(result, &error)) {
            log("read-only coordinated recovery verification remains pending; no device write was executed: " + error);
            return kVdisplayExitInstall;
        }
        log("approved read-only recovery plan verified_actions=" + std::to_string(result.verified_actions) +
            "/" + std::to_string(result.total_actions) +
            "; all selected source journals remain pending; no device write was executed");
        return kVdisplayExitOk;
    }
    if (command.action == VdisplayAction::ExecuteRecoveryPlan) {
        if (!process_elevated()) {
            log("administrator privileges are required to execute the approved coordinated recovery plan");
            return kVdisplayExitUsage;
        }
        DisplayRecoveryCoordinatorExecutionResult result;
        std::string error;
        if (!execute_pending_display_recovery_coordinator_plan(result, &error)) {
            log("coordinated recovery remains pending; only the approved layout restore/verification subset is executable: " + error);
            return kVdisplayExitInstall;
        }
        log("approved coordinated recovery actions completed=" + std::to_string(result.completed_actions) +
            "/" + std::to_string(result.total_actions) +
            "; source journals and the coordinator pending gate remain active");
        return kVdisplayExitOk;
    }
    if (command.action == VdisplayAction::Compensate || command.action == VdisplayAction::FinalizeCompensation) {
        return execute_display_driver_compensation_command(command, log);
    }
    if (command.action == VdisplayAction::Recover) {
        if (!process_elevated()) { log("administrator privileges are required to reconcile the driver journal"); return kVdisplayExitUsage; }
        std::string error;
        if (!display_driver_compensation_disk_idle(&error)) {
            log("uninstall compensation recovery remains pending: " + error);
            return kVdisplayExitInstall;
        }
        DisplayDriverRecoveryAcknowledgment acknowledgment;
        const auto driver_path = display_driver_pending_path();
        const auto lifecycle_path = display_driver_lifecycle_pending_path();
        const auto log_uninstall_diagnostic = [&] {
            const auto attributes = GetFileAttributesW(lifecycle_path.c_str());
            const DWORD code = attributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
            if (attributes == INVALID_FILE_ATTRIBUTES &&
                (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)) return;
            DisplayDriverCompensationAssessment assessment;
            std::string diagnostic_error, operation_id;
            if (!diagnose_display_driver_lifecycle_store(lifecycle_path, assessment, &diagnostic_error, {}, {}, {}, {}, {}, {}, &operation_id)) {
                log("uninstall diagnostic unavailable: " + diagnostic_error);
                return;
            }
            log(std::string("uninstall diagnostic class=") +
                display_driver_compensation_class_name(assessment.classification) +
                " operation=" + operation_id +
                " originally_running_now_stopped=" + std::to_string(assessment.stopped_originally_running.size()) +
                " desktop=" + display_uninstall_desktop_check_name(assessment.desktop.classification) +
                " missing_original_outputs=" + std::to_string(assessment.desktop.missing_original_virtual_outputs.size()) +
                " compensation_authorized=false detail=" + assessment.detail);
        };
        const DWORD driver_attributes = GetFileAttributesW(driver_path.c_str());
        const bool driver_absent = driver_attributes == INVALID_FILE_ATTRIBUTES &&
            (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND);
        if (driver_attributes == INVALID_FILE_ATTRIBUTES && !driver_absent) {
            log("driver recovery remains pending: cannot inspect the durable driver journal");
            return kVdisplayExitInstall;
        }
        bool command_acknowledged = false;
        if (driver_attributes != INVALID_FILE_ATTRIBUTES || !driver_absent) {
            bool recovered = command.acknowledge_unchanged_install
                ? acknowledge_unchanged_unknown_display_driver_store(driver_path, &error, {}, &acknowledgment)
                : recover_display_driver_store(driver_path, &error);
            if (!recovered && command.acknowledge_abandoned_uninstall) {
                error.clear();
                recovered = acknowledge_unknown_uninstall_driver_store(
                    driver_path, &error, {}, &acknowledgment);
                command_acknowledged = recovered;
            }
            if (!recovered) {
                log("driver recovery remains pending: " + error);
                log_uninstall_diagnostic();
                return kVdisplayExitInstall;
            }
            if (command.acknowledge_unchanged_install) {
                log("administrator acknowledged unchanged install; decision_id=" +
                    acknowledgment.decision_id + " actor_sid=" + acknowledgment.actor_sid +
                    " acknowledged_at=" + acknowledgment.acknowledged_at);
            } else if (command_acknowledged) {
                log("administrator reviewed the unknown uninstall command; action=" +
                    std::string(acknowledgment.kind == 2 ? "stop/remove" : "unknown") +
                    " decision_id=" + acknowledgment.decision_id + " actor_sid=" +
                    acknowledgment.actor_sid + " acknowledged_at=" + acknowledgment.acknowledged_at);
            } else {
                log("driver transaction reconciled; no driver command was replayed");
            }
        } else if (command.acknowledge_unchanged_install) {
            log("driver recovery remains pending: there is no driver transaction to acknowledge");
            return kVdisplayExitInstall;
        }
        const DWORD lifecycle_attributes = GetFileAttributesW(lifecycle_path.c_str());
        const bool lifecycle_absent = lifecycle_attributes == INVALID_FILE_ATTRIBUTES &&
            (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND);
        if (lifecycle_attributes == INVALID_FILE_ATTRIBUTES && !lifecycle_absent) {
            log("uninstall lifecycle recovery remains pending: cannot inspect its durable journal");
            return kVdisplayExitInstall;
        }
        if (!lifecycle_absent) {
            DisplayDriverLifecycleAcknowledgment lifecycle_acknowledgment;
            if (!recover_display_driver_lifecycle_store(lifecycle_path, &error,
                    command.acknowledge_abandoned_uninstall, {}, &lifecycle_acknowledgment)) {
                log("uninstall lifecycle recovery remains pending: " + error);
                log_uninstall_diagnostic();
                return kVdisplayExitInstall;
            }
            if (!lifecycle_acknowledgment.decision_id.empty()) {
                log("administrator abandoned the partial uninstall; decision_id=" +
                    lifecycle_acknowledgment.decision_id + " actor_sid=" +
                    lifecycle_acknowledgment.actor_sid + " acknowledged_at=" +
                    lifecycle_acknowledgment.acknowledged_at);
            } else {
                log("uninstall lifecycle reconciled from complete device inventory; no driver command was replayed");
            }
        } else if (command.acknowledge_abandoned_uninstall && !command_acknowledged) {
            log("uninstall lifecycle recovery remains pending: there is no uninstall transaction to acknowledge");
            return kVdisplayExitInstall;
        } else if (command_acknowledged) {
            log("unknown uninstall command was acknowledged; continuing persistent-mode and topology recovery");
        }
        const auto mode_recovery = recover_persistent_display_mode_state(&error);
        if (mode_recovery == PersistentModeRecoveryResult::Failed) {
            log("persistent mode recovery remains pending: " + error); return kVdisplayExitInstall;
        }
        if (mode_recovery == PersistentModeRecoveryResult::Restored)
            log("persistent mode recovery restored the saved runtime and profile modes");
        else if (mode_recovery == PersistentModeRecoveryResult::Skipped)
            log("persistent mode recovery preserved an external or unexpected mode change: " + error);
        else if (mode_recovery == PersistentModeRecoveryResult::Retained)
            log("verified persistent mode configuration was retained");
        const auto topology = recover_display_topology_state(&error);
        if (topology == DisplayTopologyRestore::Failed) {
            log("topology recovery remains pending: " + error); return kVdisplayExitInstall;
        }
        if (topology == DisplayTopologyRestore::Skipped)
            log("topology recovery was skipped to preserve an external display change: " + error);
        else if (topology == DisplayTopologyRestore::Restored)
            log("topology recovery restored the saved display layout");
        else if (driver_absent && lifecycle_absent && mode_recovery == PersistentModeRecoveryResult::Unchanged)
            log("no topology, persistent mode or driver recovery was pending");
        return kVdisplayExitOk;
    }
    std::string lease_error;
    auto lease = DisplayChangeLease::topology(&lease_error);
    if (!lease) {
        log("display operation refused: " + lease_error);
        return kVdisplayExitCount;
    }
    if (!process_elevated()) {
        log("administrator privileges are required for install, uninstall and set-count");
        return kVdisplayExitUsage;
    }
    // Every record read or write below must happen in a directory that other
    // accounts cannot change; fail closed if that cannot be guaranteed.
    std::string state_error;
    if (!harden_virtual_display_state_directory(&state_error)) {
        log("cannot secure the state directory: " + state_error);
        return command.action == VdisplayAction::Uninstall ? kVdisplayExitUninstall
                                                           : kVdisplayExitInstall;
    }
    if (command.action == VdisplayAction::Install) {
        std::string detail;
        std::string version;
        std::string package_sha256;
        VirtualDisplayPackageGuard guard;
        const VirtualDisplayPackageStatus check = verify_virtual_display_package(
            command.package_dir, &detail, &version, &package_sha256, &guard);
        if (check != VirtualDisplayPackageStatus::Ok) {
            // A rejected package changes nothing, so an existing install
            // record keeps its ownership and only the error is refreshed.
            VirtualDisplayInstallRecord record;
            VirtualDisplayInstallRecord previous;
            if (read_install_record(&previous)) {
                record = previous;
            } else {
                record.owned = false;
            }
            if (!version.empty()) {
                record.package_version = version;
            }
            if (!package_sha256.empty()) {
                record.package_sha256 = package_sha256;
            }
            if (record.installed_at.empty()) {
                record.installed_at = virtual_display_timestamp_utc();
            }
            record.last_error = detail;
            std::string ignored;
            write_install_record(record, &ignored);
            log("package rejected: " + detail);
            if (check == VirtualDisplayPackageStatus::SignatureMismatch) {
                return kVdisplayExitSignature;
            }
            if (check == VirtualDisplayPackageStatus::Unsupported) {
                return kVdisplayExitUnsupported;
            }
            return kVdisplayExitPackage;
        }
        std::unique_ptr<VirtualDisplayProvider> provider = make_virtual_display_provider(
            VirtualDisplayProviderKind::Usbmmidd, command.package_dir);
        // A driver that was already present belongs to whoever installed it:
        // this run may reuse it but must not claim it for later uninstall.
        const VirtualDisplayProbe before_install = probe_virtual_display();
        if (!usable_virtual_display_probe(before_install, &detail)) {
            log("install refused before ownership determination: " + detail);
            return kVdisplayExitInstall;
        }
        const bool already_present =
            before_install.adapter_present || before_install.service_registered;
        VirtualDisplayInstallRecord previous;
        const bool have_previous = read_install_record(&previous);
        VirtualDisplayInstallRecord record;
        if (have_previous) record = previous;
        record.package_version = version;
        record.package_sha256 = package_sha256;
        if (record.installed_at.empty()) record.installed_at = virtual_display_timestamp_utc();
        record.owned = (have_previous && previous.owned) || !already_present;
        if (!already_present) {
            record.transaction_id = new_install_transaction_id();
            if (record.transaction_id.empty()) {
                log("install refused: cannot create a durable transaction identity");
                return kVdisplayExitInstall;
            }
        }
        record.last_error.clear();
        std::string error;
        VirtualDisplayInstallTransaction transaction;
        transaction.previous_present = have_previous;
        if (have_previous) transaction.previous = previous;
        transaction.resulting = record;
        const bool installed = already_present
            ? provider->install(&error, lease.get())
            : provider->install_transaction(&error, lease.get(), &transaction);
        if (!installed) {
            std::string pending;
            if (!display_driver_disk_idle(&pending)) {
                log("install recovery remains pending: " + pending);
            } else {
                VirtualDisplayInstallRecord failed = record;
                VirtualDisplayInstallRecord committed;
                const bool this_transaction_committed = !already_present &&
                    read_install_record(&committed) && committed.owned &&
                    committed.transaction_id == record.transaction_id &&
                    committed.package_sha256 == record.package_sha256;
                failed.owned = (have_previous && previous.owned) || this_transaction_committed;
                failed.last_error = error;
                std::string save_error;
                if (!write_install_record(failed, &save_error)) {
                    log("cannot persist driver ownership: " + save_error);
                    log("install failed: " + error);
                    return kVdisplayExitInstall;
                }
            }
            log("install failed: " + error);
            return error.find("timed out") != std::string::npos ? kVdisplayExitNoDevice
                                                                : kVdisplayExitInstall;
        }
        const int completed =
            finish_virtual_display_install(*provider, record, command.count, &error, lease.get());
        if (completed != kVdisplayExitOk) {
            log(error);
            return completed;
        }
        const VirtualDisplayStatus status = provider->status();
        log("installed usbmmidd with " + std::to_string(status.active_monitors) +
            " active monitor(s)");
        return kVdisplayExitOk;
    }
    if (command.action == VdisplayAction::Uninstall) {
        VirtualDisplayInstallRecord record;
        if (!read_install_record(&record) || !record.owned) {
            log("the usbmmidd driver was not installed by chast; leaving it in place");
            return kVdisplayExitOk;
        }
        std::unique_ptr<VirtualDisplayProvider> provider = make_virtual_display_provider(
            VirtualDisplayProviderKind::Usbmmidd, default_virtual_display_package_dir());
        std::string error;
        if (!provider->uninstall(&error, lease.get())) {
            const auto original_record = virtual_display_install_json(record);
            record.last_error = error;
            std::string ignored;
            // An unsuccessful uninstall must not overwrite a replacement
            // installation's ownership while saving its own diagnostic.
            commit_virtual_display_install_transaction(true, original_record,
                virtual_display_install_json(record), &ignored);
            log("uninstall failed: " + error);
            return kVdisplayExitUninstall;
        }
        DeleteFileW(virtual_display_state_path().c_str());
        log("the usbmmidd driver was removed");
        return kVdisplayExitOk;
    }
    std::unique_ptr<VirtualDisplayProvider> provider = make_virtual_display_provider(
        VirtualDisplayProviderKind::Usbmmidd, default_virtual_display_package_dir());
    if (provider->status().state == VirtualDisplayState::NotInstalled) {
        log("set-count failed: usbmmidd is not installed");
        return kVdisplayExitInstall;
    }
    std::string error;
    if (!provider->set_monitor_count(command.count, &error, lease.get())) {
        log("set-count failed: " + error);
        return error.find("at most") != std::string::npos ? kVdisplayExitCount
                                                          : kVdisplayExitNoDevice;
    }
    log("monitor count set to " + std::to_string(command.count));
    return kVdisplayExitOk;
}

bool virtual_display_platform_supported(std::string* reason) {
    auto fail = [reason](const char* text) {
        if (reason != nullptr) {
            *reason = text;
        }
        return false;
    };
#if defined(_M_ARM64) || defined(__aarch64__)
    return fail("usbmmidd ships an x64 driver only; ARM64 is not supported");
#elif defined(_M_X64) || defined(__x86_64__)
    // VerifyVersionInfo reports the compatibility manifest's version, so the
    // real build number is read from RtlGetVersion instead.
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    const auto get_version =
        ntdll != nullptr
            ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"))
            : nullptr;
    RTL_OSVERSIONINFOW version{};
    version.dwOSVersionInfoSize = sizeof(version);
    if (get_version == nullptr || get_version(&version) != 0) {
        return fail("the Windows version could not be read");
    }
    if (version.dwMajorVersion < 10 ||
        (version.dwMajorVersion == 10 && version.dwBuildNumber < 17763)) {
        return fail("usbmmidd needs Windows 10 1809 or newer");
    }
    if (reason != nullptr) {
        reason->clear();
    }
    return true;
#else
    return fail("only the x64 build supports a virtual display");
#endif
}

}  // namespace chast
