#define NOMINMAX
#include "chast/clipboard_staging.h"
#include "chast/security.h"
#include <windows.h>
#include <algorithm>
#include <array>
#include <chrono>

namespace chast {
namespace {
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE handle = INVALID_HANDLE_VALUE) : value(handle) {}
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (value != INVALID_HANDLE_VALUE) CloseHandle(value);
        value = std::exchange(other.value, INVALID_HANDLE_VALUE); return *this;
    }
    Handle(const Handle&) = delete;
};
bool failed(std::string& error, const char* message) {
    error = std::string(message) + " (Windows error " + std::to_string(GetLastError()) + ")";
    return false;
}
std::wstring system_path(const std::filesystem::path& path) {
    const auto text = path.wstring();
    if (text.starts_with(L"\\\\?\\")) return text;
    if (text.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + text.substr(2);
    return L"\\\\?\\" + text;
}
std::wstring final_path(HANDLE handle) {
    const DWORD needed = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!needed) return {};
    std::vector<wchar_t> path(needed + 1);
    const DWORD size = GetFinalPathNameByHandleW(handle, path.data(), static_cast<DWORD>(path.size()),
        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!size || size >= path.size()) return {};
    std::wstring resolved(path.data(), size);
    // Parse canonical drive/UNC parents without treating the Win32 extended
    // prefix as an extra directory. Restore it only at each system call.
    if (resolved.starts_with(L"\\\\?\\UNC\\")) resolved = L"\\\\" + resolved.substr(8);
    else if (resolved.starts_with(L"\\\\?\\")) resolved.erase(0, 4);
    return resolved;
}
bool plain_directory(HANDLE handle) {
    BY_HANDLE_FILE_INFORMATION info{};
    return GetFileInformationByHandle(handle, &info) &&
        (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
}
bool same_identity(const BY_HANDLE_FILE_INFORMATION& a, const BY_HANDLE_FILE_INFORMATION& b) {
    return a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
        a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow;
}
// Pin each ancestor so a path walk cannot be redirected by a concurrent
// rename. Each child is opened without following a reparse point as well.
bool pin_parents(const std::filesystem::path& base, std::vector<Handle>& pins, std::string& error) {
    std::vector<std::filesystem::path> paths;
    for (auto path = base; !path.empty(); path = path.parent_path()) {
        paths.push_back(path);
        if (path == path.root_path()) break;
    }
    std::reverse(paths.begin(), paths.end());
    for (const auto& path : paths) {
        Handle handle(CreateFileW(system_path(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (handle.value == INVALID_HANDLE_VALUE || !plain_directory(handle.value))
            return failed(error, "cannot pin a plain clipboard staging parent");
        pins.push_back(std::move(handle));
    }
    return true;
}
bool mark_deleted(HANDLE handle, std::string& error) {
    FILE_DISPOSITION_INFO disposition{TRUE};
    return SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition)) ||
        failed(error, "cannot delete a clipboard staging entry");
}
bool clear_directory(const std::filesystem::path& path, unsigned depth, size_t& count, std::string& error) {
    if (depth > 64) { error = "clipboard staging cleanup exceeds the directory depth limit"; return false; }
    WIN32_FIND_DATAW entry{};
    const auto pattern = system_path(path / L"*");
    const HANDLE search = FindFirstFileW(pattern.c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND) return true;
        return failed(error, "cannot enumerate a clipboard staging directory");
    }
    struct Search { HANDLE value; ~Search() { FindClose(value); } } guard{search};
    do {
        if (std::wstring_view(entry.cFileName) == L"." || std::wstring_view(entry.cFileName) == L"..") continue;
        if (++count > 32768) { error = "clipboard staging cleanup exceeds the entry limit"; return false; }
        const auto child = path / entry.cFileName;
        Handle handle(CreateFileW(system_path(child).c_str(), DELETE | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (handle.value == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND) continue;
            return failed(error, "cannot open a clipboard staging entry for cleanup");
        }
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle.value, &info))
            return failed(error, "cannot inspect a clipboard staging entry");
        if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            error = "clipboard staging contains a reparse point; cleanup is pending"; return false;
        }
        if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
            !clear_directory(child, depth + 1, count, error)) return false;
        if (!mark_deleted(handle.value, error)) return false;
    } while (FindNextFileW(search, &entry));
    return GetLastError() == ERROR_NO_MORE_FILES || failed(error, "clipboard staging enumeration failed");
}
} // namespace

struct ClipboardStaging::State : std::enable_shared_from_this<ClipboardStaging::State> {
    std::string directory;
    std::filesystem::path path;
    Handle root;
    std::vector<Handle> parents;
    BY_HANDLE_FILE_INFORMATION identity{};
    std::shared_ptr<detail::FileCleanupResult> result = std::make_shared<detail::FileCleanupResult>();
    std::mutex mutex;
    std::vector<FileCleanupObservation> receivers;
    ClipboardWorker::Cancellation publication;
    bool retired = false;
    bool deletion_requested = false;
    bool identity_known = false;
    std::atomic<bool> running{false};

    bool attempt() {
        ClipboardWorker::Cancellation pending;
        std::vector<FileCleanupObservation> files;
        { std::lock_guard lock(mutex); pending = publication; files = receivers; }
        const bool drained = pending.complete() && std::all_of(files.begin(), files.end(), [](const auto& file) {
            const auto status = file.status();
            return status.observed && status.cleanup_requested && status.calls_drained &&
                status.file_closed && status.hash_closed && status.worker_joined && status.access_released;
        });
        {
            std::lock_guard lock(result->mutex);
            result->status.calls_drained = drained;
            if (!drained) return false;
            result->status.in_progress = true;
            ++result->status.cleanup_attempts;
        }
        std::string error;
        bool removed = false;
        if (!deletion_requested) {
            size_t count = 0;
            if (clear_directory(path, 0, count, error) && mark_deleted(root.value, error)) {
                deletion_requested = true;
                root = Handle{};
            }
        }
        if (deletion_requested) {
            // The directory is resolved only after the original object is
            // gone. A replacement belongs to somebody else and is untouched.
            Handle current(CreateFileW(system_path(path).c_str(), FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            if (current.value == INVALID_HANDLE_VALUE) {
                const DWORD code = GetLastError();
                removed = code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
                if (!removed) failed(error, "clipboard staging deletion is still pending");
            } else {
                BY_HANDLE_FILE_INFORMATION info{};
                removed = GetFileInformationByHandle(current.value, &info) && !same_identity(identity, info);
                if (!removed) error = "the original clipboard staging directory is still present";
            }
        }
        if (removed) {
            error.clear(); parents.clear();
            std::lock_guard lock(mutex); receivers.clear(); publication = {};
        }
        {
            std::lock_guard lock(result->mutex);
            auto& status = result->status;
            status.in_progress = false; status.error = std::move(error);
            status.artifacts_resolved = removed;
            status.disposition = removed ? FileCleanupDisposition::Removed : FileCleanupDisposition::Unknown;
        }
        return removed;
    }

    bool start_worker() {
        {
            std::lock_guard lock(result->mutex);
            if (result->status.complete()) return true;
            if (!identity_known) { result->status.retryable = false; return false; }
        }
        { std::lock_guard lock(mutex); if (!retired) return false; }
        if (running.exchange(true)) return false;
        try {
            std::thread([state = shared_from_this()] {
                try {
                    while (!state->attempt()) std::this_thread::sleep_for(std::chrono::seconds(1));
                } catch (...) {
                    std::lock_guard lock(state->result->mutex);
                    state->result->status.in_progress = false;
                    state->result->status.error = "clipboard staging cleanup worker failed";
                }
                state->running = false;
            }).detach();
        } catch (...) {
            running = false;
            std::lock_guard lock(result->mutex);
            result->status.error = "cannot start the clipboard staging cleanup worker";
        }
        return false;
    }
};

std::shared_ptr<ClipboardStaging> ClipboardStaging::create(const std::filesystem::path& base, std::string* error,
    std::function<bool(const std::filesystem::path&)> after_create) {
    if (error) error->clear();
    auto state = std::make_shared<State>();
    std::string failure;
    Handle parent(CreateFileW(system_path(base).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    const auto resolved = parent.value == INVALID_HANDLE_VALUE ? std::wstring{} : final_path(parent.value);
    if (resolved.empty() || !pin_parents(resolved, state->parents, failure)) {
        if (error) *error = failure.empty() ? "cannot resolve the clipboard staging parent" : failure;
        return {};
    }
    for (unsigned attempt = 0; attempt != 8; ++attempt) {
        std::array<uint8_t, 16> random{};
        if (!secure_random(random.data(), random.size())) break;
        const auto name = "chast-clipboard-" + hex_encode(random.data(), random.size()) + "-in";
        state->path = std::filesystem::path(resolved) / name;
        const auto utf8 = state->path.u8string(); state->directory.assign(utf8.begin(), utf8.end());
        auto& status = state->result->status;
        status.resource = "clipboard_staging"; status.name = name; status.observed = true;
        status.file_closed = status.hash_closed = true;
        auto original = std::shared_ptr<ClipboardStaging>(new ClipboardStaging(state));
        if (CreateDirectoryW(system_path(state->path).c_str(), nullptr)) {
            bool proceed = true; try { if (after_create) proceed = after_create(state->path); } catch (...) { proceed = false; }
            if (!proceed) {
                status.error = "created clipboard staging directory has no verified original identity"; status.retryable = false;
                if (error) *error = status.error; return original;
            }
            state->root = Handle(CreateFileW(system_path(state->path).c_str(), DELETE | FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            if (state->root.value == INVALID_HANDLE_VALUE || !plain_directory(state->root.value) ||
                !GetFileInformationByHandle(state->root.value, &state->identity)) {
                status.error = "cannot hold the created clipboard staging directory; preserve its unknown cleanup obligation";
                status.retryable = false; if (error) *error = status.error;
                // Do not delete through an unverified path after an open failure.
                return original;
            }
            state->identity_known = true; return original;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) break;
    }
    if (error) *error = "cannot create a unique clipboard staging directory";
    return {};
}
ClipboardStaging::~ClipboardStaging() = default;
const std::string& ClipboardStaging::directory() const { return state_->directory; }
void ClipboardStaging::add_receiver(FileCleanupObservation receiver) {
    std::lock_guard lock(state_->mutex);
    if (!state_->retired) state_->receivers.push_back(std::move(receiver));
}
FileCleanupObservation ClipboardStaging::observe() const {
    return FileCleanupObservation(state_->result, [state = state_] { return state->start_worker(); });
}
void ClipboardStaging::retire(ClipboardWorker::Cancellation publication) {
    {
        std::lock_guard lock(state_->mutex);
        // Preserve the cancellation of the original list on repeated retire.
        if (!state_->retired) { state_->retired = true; state_->publication = std::move(publication); }
    }
    { std::lock_guard lock(state_->result->mutex); state_->result->status.cleanup_requested = true; }
    state_->start_worker();
}

} // namespace chast
