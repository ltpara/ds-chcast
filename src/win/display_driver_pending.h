#pragma once
#include <windows.h>
#include <string>
#include <string_view>

namespace chast {
inline std::wstring display_driver_pending_path() {
    wchar_t buffer[32768]{};
    const auto size = GetEnvironmentVariableW(L"ProgramData", buffer, 32768);
    return (size && size < 32768 ? std::wstring(buffer, size) : L"C:\\ProgramData") +
        L"\\chast\\display-driver.pending";
}
inline std::wstring display_driver_lifecycle_pending_path() {
    auto path = display_driver_pending_path();
    constexpr std::wstring_view name = L"display-driver.pending";
    if (path.size() < name.size() || path.compare(path.size() - name.size(), name.size(), name) != 0)
        return {};
    path.resize(path.size() - name.size());
    return path + L"display-driver-lifecycle.pending";
}
inline std::wstring display_driver_compensation_pending_path() {
    return display_driver_pending_path() + L".compensation";
}
inline std::wstring display_driver_finalization_pending_path() {
    return display_driver_compensation_pending_path() + L".finalization";
}
inline bool display_driver_finalization_disk_idle(std::string* error = nullptr) {
    const auto path = display_driver_finalization_pending_path();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    }
    if (error) *error = "rollback finalization is pending or unreadable; preserve its journals and resume only their archival";
    return false;
}
inline bool display_driver_compensation_disk_idle(std::string* error = nullptr) {
    if (!display_driver_finalization_disk_idle(error)) return false;
    const auto path = display_driver_compensation_pending_path();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    }
    if (error) *error = "uninstall compensation is pending or cannot be inspected; preserve its durable recovery record";
    return false;
}
// Read-only and deliberately independent of the record decoder: corrupt,
// inaccessible and untrusted records must all block new display changes.
inline bool display_driver_disk_idle(std::string* error = nullptr) {
    const auto absent = [](const std::wstring& path) {
        if (path.empty()) return false;
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
        const auto code = GetLastError();
        return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
    };
    if (absent(display_driver_pending_path()) && absent(display_driver_lifecycle_pending_path()) &&
        display_driver_compensation_disk_idle()) return true;
    if (error) *error = "a durable driver or uninstall lifecycle transaction is pending or cannot be inspected; use --vdisplay recover";
    return false;
}
inline bool display_driver_command_disk_idle(std::string* error = nullptr) {
    const auto path = display_driver_pending_path();
    if (path.empty()) return false;
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    }
    if (error) *error = "a durable driver command is pending or cannot be inspected; use --vdisplay recover";
    return false;
}
} // namespace chast
