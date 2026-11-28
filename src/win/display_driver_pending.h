#pragma once
#include <windows.h>
#include <string>

namespace chast {
inline std::wstring display_driver_pending_path() {
    wchar_t buffer[32768]{};
    const auto size = GetEnvironmentVariableW(L"ProgramData", buffer, 32768);
    return (size && size < 32768 ? std::wstring(buffer, size) : L"C:\\ProgramData") +
        L"\\chast\\display-driver.pending";
}
// Read-only and deliberately independent of the record decoder: corrupt,
// inaccessible and untrusted records must all block new display changes.
inline bool display_driver_disk_idle(std::string* error = nullptr) {
    const auto attributes = GetFileAttributesW(display_driver_pending_path().c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    }
    if (error) *error = "a durable driver transaction is pending or cannot be inspected; use --vdisplay recover";
    return false;
}
} // namespace chast
