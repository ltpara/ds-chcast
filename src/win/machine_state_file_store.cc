#define NOMINMAX
#include "win/machine_state_file_store.h"
#include "chast/machine_state_security.h"
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <filesystem>
#include <vector>

namespace chast {
namespace {
bool fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}

std::wstring path_of(HANDLE file) {
    constexpr DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
    const DWORD required = GetFinalPathNameByHandleW(file, nullptr, 0, flags);
    if (!required) return {};
    std::vector<wchar_t> path(static_cast<size_t>(required) + 1);
    const DWORD size = GetFinalPathNameByHandleW(file, path.data(), static_cast<DWORD>(path.size()), flags);
    return size && size < path.size() ? std::wstring(path.data(), size) : std::wstring();
}

void strip_extended_prefix(std::wstring& path) {
    if (path.starts_with(L"\\\\?\\UNC\\")) path = L"\\\\" + path.substr(8);
    else if (path.starts_with(L"\\\\?\\")) path.erase(0, 4);
}

bool staged_path(const std::wstring& destination, std::wstring& staged, std::string* error) {
    std::array<BYTE, 16> random{};
    if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()),
            BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        return fail(error, "cannot generate a unique temporary machine-state filename");
    static constexpr wchar_t hex[] = L"0123456789abcdef";
    staged = (std::filesystem::path(destination).parent_path() / L".chast-stage-").wstring();
    for (const BYTE byte : random) {
        staged.push_back(hex[byte >> 4]);
        staged.push_back(hex[byte & 15]);
    }
    return true;
}
} // namespace

bool machine_state_store_identity_matches(HANDLE file, const std::wstring& path,
    std::string* error) {
    if (error) error->clear();
    if (!file || file == INVALID_HANDLE_VALUE || path.empty())
        return fail(error, "machine-state file handle or fixed path is invalid");
    std::wstring actual = path_of(file);
    const DWORD required = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (actual.empty() || !required)
        return fail(error, "cannot resolve machine-state file identity");
    std::vector<wchar_t> full(static_cast<size_t>(required) + 1);
    const DWORD size = GetFullPathNameW(path.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (!size || size >= full.size())
        return fail(error, "cannot resolve the expected machine-state file path");
    std::wstring expected(full.data(), size);
    strip_extended_prefix(actual);
    strip_extended_prefix(expected);
    if (CompareStringOrdinal(actual.c_str(), -1, expected.c_str(), -1, TRUE) != CSTR_EQUAL)
        return fail(error, "machine-state file handle does not name its fixed path");
    const auto parent = std::filesystem::path(path).parent_path().wstring();
    if (!machine_state_directory_trusted(parent, error) ||
        !machine_state_file_handle_trusted(file, error)) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileInformationByHandle(file, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        info.nNumberOfLinks != 1)
        return fail(error, "machine-state object is not one trusted regular file");
    return true;
}

HANDLE create_staged_machine_state_file(const std::wstring& destination,
    std::wstring& staged, std::string* error) {
    if (error) error->clear();
    const auto directory = std::filesystem::path(destination).parent_path().wstring();
    if (destination.empty() || !machine_state_directory_trusted(directory, error))
        return INVALID_HANDLE_VALUE;
    for (unsigned attempt = 0; attempt != 8; ++attempt) {
        if (!staged_path(destination, staged, error)) return INVALID_HANDLE_VALUE;
        HANDLE file = CreateFileW(staged.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL |
            WRITE_DAC | WRITE_OWNER, FILE_SHARE_READ, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const DWORD code = GetLastError();
            if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) continue;
            if (error) *error = "cannot create a staged machine-state file (Windows error " +
                std::to_string(code) + ")";
            return INVALID_HANDLE_VALUE;
        }
        // CREATE_NEW may inherit a DACL without SE_DACL_PROTECTED. Validate
        // and harden the exclusive no-follow handle before applying the full
        // published-file trust check; no contents have been written yet.
        if (!harden_machine_state_file_handle(file, staged, error) ||
            !machine_state_store_identity_matches(file, staged, error)) {
            CloseHandle(file);
            DeleteFileW(staged.c_str());
            return INVALID_HANDLE_VALUE;
        }
        return file;
    }
    fail(error, "cannot allocate a unique staged machine-state filename");
    return INVALID_HANDLE_VALUE;
}

void discard_staged_machine_state_file(HANDLE file, const std::wstring& staged) {
    if (file && file != INVALID_HANDLE_VALUE) {
        // After a successful rename, never mark the authoritative destination
        // for deletion through a handle that used to name the stage.
        if (!machine_state_store_identity_matches(file, staged, nullptr)) return;
        FILE_DISPOSITION_INFO disposition{TRUE};
        SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    } else if (!staged.empty()) {
        DeleteFileW(staged.c_str());
    }
}

bool publish_staged_machine_state_file(HANDLE file, const std::wstring& staged,
    const std::wstring& destination, std::string* error) {
    if (!machine_state_store_identity_matches(file, staged, error) || !FlushFileBuffers(file))
        return fail(error, "cannot verify and flush the staged machine-state file");
    std::vector<BYTE> storage(sizeof(FILE_RENAME_INFO) + (destination.size() + 1) * sizeof(wchar_t));
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    rename->ReplaceIfExists = FALSE;
    rename->RootDirectory = nullptr;
    rename->FileNameLength = static_cast<DWORD>(destination.size() * sizeof(wchar_t));
    std::copy(destination.c_str(), destination.c_str() + destination.size() + 1, rename->FileName);
    if (!SetFileInformationByHandle(file, FileRenameInfo, rename, static_cast<DWORD>(storage.size())))
        return fail(error, "cannot publish machine-state file without replacing existing state");
    if (!machine_state_store_identity_matches(file, destination, error))
        return fail(error, "machine-state file was published but its final identity could not be verified; preserve it");
    return true;
}

} // namespace chast
