#include "chast/wallpaper.h"

#define NOMINMAX
#define UNICODE
#define _UNICODE

#include <windows.h>
#include <sddl.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifndef SPI_GETDESKTOPWALLPAPER
#define SPI_GETDESKTOPWALLPAPER 0x002B
#endif

namespace chast {

namespace {

constexpr wchar_t kWallpapersKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Wallpapers";
constexpr wchar_t kWallpaperValue[] = L"BackgroundHistoryPath0";

std::wstring widen(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                         static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(),
                        size);
    return out;
}

std::string narrow(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(),
                                         static_cast<int>(text.size()), nullptr, 0, nullptr,
                                         nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(),
                        size, nullptr, nullptr);
    return out;
}

std::string win32_error(DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    std::wstring text = length != 0 ? std::wstring(buffer, length)
                                    : L"error " + std::to_wstring(code);
    if (buffer != nullptr) {
        LocalFree(buffer);
    }
    while (!text.empty() &&
           (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ')) {
        text.pop_back();
    }
    return narrow(text);
}

std::wstring read_registry_wallpaper(HKEY root, const std::wstring& prefix) {
    HKEY key = nullptr;
    const std::wstring path = prefix + kWallpapersKey;
    if (RegOpenKeyExW(root, path.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return {};
    }
    std::vector<wchar_t> buffer(32768, L'\0');
    DWORD type = 0;
    DWORD bytes = static_cast<DWORD>(buffer.size() * sizeof(wchar_t));
    const LSTATUS status =
        RegQueryValueExW(key, kWallpaperValue, nullptr, &type,
                         reinterpret_cast<LPBYTE>(buffer.data()), &bytes);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS || type != REG_SZ || bytes < sizeof(wchar_t)) {
        return {};
    }
    const size_t length = bytes / sizeof(wchar_t);
    size_t end = 0;
    while (end < length && buffer[end] != L'\0') {
        ++end;
    }
    return std::wstring(buffer.data(), end);
}

// The service runs as SYSTEM inside the user's session, so its HKCU is the
// system profile. Ask the shell's process token for the interactive user SID
// and read that user's wallpaper history instead.
std::wstring shell_user_prefix() {
    const HWND shell = GetShellWindow();
    if (shell == nullptr) {
        return {};
    }
    DWORD process_id = 0;
    GetWindowThreadProcessId(shell, &process_id);
    if (process_id == 0) {
        return {};
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
    if (process == nullptr) {
        return {};
    }
    HANDLE token = nullptr;
    const BOOL opened = OpenProcessToken(process, TOKEN_QUERY, &token);
    CloseHandle(process);
    if (!opened || token == nullptr) {
        return {};
    }
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<uint8_t> data(size);
    const BOOL read = size != 0 &&
                      GetTokenInformation(token, TokenUser, data.data(), size, &size);
    CloseHandle(token);
    if (!read) {
        return {};
    }
    const PSID sid = reinterpret_cast<TOKEN_USER*>(data.data())->User.Sid;
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text) || text == nullptr) {
        return {};
    }
    std::wstring prefix(text);
    LocalFree(text);
    return prefix + L"\\";
}

std::wstring current_wallpaper() {
    std::vector<wchar_t> buffer(32768, L'\0');
    if (SystemParametersInfoW(SPI_GETDESKTOPWALLPAPER,
                              static_cast<UINT>(buffer.size()), buffer.data(), 0)) {
        // An empty answer means a solid-color desktop; falling back to the
        // history here would restore a stale image after the session.
        return std::wstring(buffer.data());
    }
    std::wstring path = read_registry_wallpaper(HKEY_CURRENT_USER, L"");
    if (!path.empty()) {
        return path;
    }
    const std::wstring prefix = shell_user_prefix();
    if (!prefix.empty()) {
        return read_registry_wallpaper(HKEY_USERS, prefix);
    }
    return {};
}

bool set_wallpaper(const std::wstring& path, std::string* error) {
    if (!SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0,
                               const_cast<wchar_t*>(path.c_str()),
                               SPIF_UPDATEINIFILE | SPIF_SENDCHANGE)) {
        *error = "SystemParametersInfo(SPI_SETDESKWALLPAPER) failed: " +
                 win32_error(GetLastError());
        return false;
    }
    return true;
}

WallpaperPlatform default_platform() {
    WallpaperPlatform platform;
    platform.current = [](std::wstring& out, std::string*) { out = current_wallpaper(); return true; };
    platform.set = set_wallpaper;
    platform.live_current = [](std::wstring& out, std::string* error) {
        std::vector<wchar_t> buffer(32768, L'\0');
        if (!SystemParametersInfoW(SPI_GETDESKTOPWALLPAPER, static_cast<UINT>(buffer.size()), buffer.data(), 0)) {
            if (error) *error = "live wallpaper state cannot be verified: " + win32_error(GetLastError());
            return false;
        }
        out = buffer.data(); return true;
    };
    return platform;
}

bool restore_unchanged(const WallpaperPlatform& platform, const std::wstring& original,
        bool* skipped, std::string* error) {
    try {
        std::wstring current;
        const auto& query = platform.live_current ? platform.live_current : platform.current;
        if (!query || !query(current, error)) return false;
        if (!current.empty()) {
            *skipped = _wcsicmp(current.c_str(), original.c_str()) != 0;
            return true; // Already restored, or an external owner replaced our blank desktop.
        }
        return platform.set && platform.set(original, error);
    } catch (...) {
        if (error) *error = "wallpaper restoration platform query/change failed";
        return false;
    }
}

bool remove_backup(const std::filesystem::path& path, std::string* error) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    if (ec && error) *error = "wallpaper backup cleanup failed: " + ec.message();
    return !ec;
}

bool read_backup(const std::filesystem::path& path, std::wstring& wallpaper,
                 std::string* error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        *error = "the wallpaper backup cannot be read";
        return false;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty() || line[0] == '#') {
            continue;
        }
        wallpaper = widen(line);
        return true;
    }
    return true;
}

bool write_backup(const std::filesystem::path& path, const std::wstring& wallpaper,
                  std::string* error) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        *error = "the wallpaper backup cannot be written next to the settings file";
        return false;
    }
    out << "# chast wallpaper backup; restored when the session ends or the host restarts\n"
        << narrow(wallpaper) << "\n";
    out.flush();
    if (!out) {
        *error = "the wallpaper backup could not be written";
        return false;
    }
    return true;
}

class Win32WallpaperRemoval final : public WallpaperRemoval {
public:
    Win32WallpaperRemoval(std::filesystem::path state_path, std::wstring wallpaper, WallpaperPlatform platform)
        : state_path_(std::move(state_path)), wallpaper_(std::move(wallpaper)), platform_(std::move(platform)) {}

    ~Win32WallpaperRemoval() override {
        std::string ignored;
        restore(&ignored);
    }

    bool restore(std::string* error) override {
        if (!active_) {
            return true;
        }
        bool skipped = false;
        if (!restore_unchanged(platform_, wallpaper_, &skipped, error)) {
            return false;
        }
        if (!remove_backup(state_path_, error)) return false;
        skipped_ = skipped;
        active_ = false;
        return true;
    }

    bool active() const override { return active_; }
    bool restore_skipped() const override { return skipped_; }

private:
    std::filesystem::path state_path_;
    std::wstring wallpaper_;
    bool active_ = true;
    bool skipped_ = false;
    WallpaperPlatform platform_;
};

}  // namespace

std::unique_ptr<WallpaperRemoval> create_wallpaper_removal(const std::string& state_path,
                                                           std::string* error) {
    return create_wallpaper_removal(state_path, error, default_platform());
}

std::unique_ptr<WallpaperRemoval> create_wallpaper_removal(const std::string& state_path,
        std::string* error, WallpaperPlatform platform) {
    if (state_path.empty()) {
        *error = "no wallpaper backup path is configured";
        return nullptr;
    }
    const std::filesystem::path backup = std::filesystem::path(widen(state_path));
    std::error_code exists_error;
    if (std::filesystem::exists(backup, exists_error)) {
        *error = "a wallpaper backup is already pending; the desktop was left as is";
        return nullptr;
    }
    std::wstring wallpaper;
    if (!platform.current || !platform.set || !platform.current(wallpaper, error)) return nullptr;
    if (wallpaper.empty()) {
        *error = "the desktop is already a solid color";
        return nullptr;
    }
    if (!write_backup(backup, wallpaper, error)) {
        return nullptr;
    }
    auto removal = std::make_unique<Win32WallpaperRemoval>(backup, wallpaper, platform);
    bool removed = false;
    try { removed = platform.set(L"", error); }
    catch (...) { if (error) *error = "wallpaper removal platform failed"; }
    if (!removed) {
        const std::string failure = error && !error->empty() ? *error : "wallpaper removal failed";
        std::string recovery_error;
        if (removal->restore(&recovery_error)) {
            if (error) *error = failure;
            return nullptr;
        }
        // Keep the restore owner when a failed call may have changed the
        // desktop. Retaining bytes without this owner cannot prove cleanup.
        if (error) *error = failure + "; restoration pending: " + recovery_error;
    }
    return removal;
}

bool restore_abandoned_wallpaper(const std::string& state_path, std::string* error) {
    return restore_abandoned_wallpaper(state_path, error, default_platform());
}

bool restore_abandoned_wallpaper(const std::string& state_path, std::string* error,
        WallpaperPlatform platform) {
    if (state_path.empty()) {
        return true;
    }
    const std::filesystem::path backup = std::filesystem::path(widen(state_path));
    std::error_code exists_error;
    if (!std::filesystem::exists(backup, exists_error)) {
        return true;
    }
    std::wstring wallpaper;
    if (!read_backup(backup, wallpaper, error)) {
        return false;
    }
    if (wallpaper.empty()) {
        return remove_backup(backup, error);
    }
    bool skipped = false;
    if (!restore_unchanged(platform, wallpaper, &skipped, error)) {
        return false;
    }
    return remove_backup(backup, error);
}

}  // namespace chast
