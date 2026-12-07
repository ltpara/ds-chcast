#define NOMINMAX

#include "chast/file_transfer.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

#include "chast/protocol.h"
#include "chast/security.h"
#include "chast/file_owner.h"
#include <openssl/evp.h>

namespace chast {

namespace {

constexpr uint8_t kSidecarVersion = 2;
constexpr char kSidecarMagic[9] = {'C', 'H', 'A', 'S', 'P', 'A', 'R', 'T', '1'};
constexpr size_t kLegacySidecarBytes = sizeof(kSidecarMagic) + 1 + 8 + 32;
constexpr size_t kSidecarBytes = kLegacySidecarBytes + 16;
constexpr size_t kIoChunk = 1024u * 1024u;
// Intermediates live in a reserved directory with hashed names, so they can
// never collide with a user file such as "backup.zip.part".
constexpr wchar_t kPartialDirectory[] = L".chast-partial";

std::wstring utf8_to_wide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(length), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                            static_cast<int>(text.size()), wide.data(), length) != length) {
        return {};
    }
    return wide;
}

std::string wide_to_utf8(const std::wstring& wide) {
    if (wide.empty()) {
        return {};
    }
    const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
                                           static_cast<int>(wide.size()), nullptr, 0, nullptr,
                                           nullptr);
    if (length <= 0) {
        return {};
    }
    std::string text(static_cast<size_t>(length), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
                            static_cast<int>(wide.size()), text.data(), length, nullptr,
                            nullptr) != length) {
        return {};
    }
    return text;
}

std::wstring long_path(const std::wstring& path) {
    if (path.rfind(L"\\\\?\\", 0) == 0) {
        return path;
    }
    if (path.rfind(L"\\\\", 0) == 0) {
        return L"\\\\?\\UNC\\" + path.substr(2);
    }
    return L"\\\\?\\" + path;
}

std::wstring absolute_path(const std::wstring& path) {
    if (path.empty() || path.rfind(L"\\\\?\\", 0) == 0) {
        return path;
    }
    const DWORD size = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (size == 0) {
        return {};
    }
    std::wstring full(size, L'\0');
    const DWORD written = GetFullPathNameW(path.c_str(), size, full.data(), nullptr);
    if (written == 0 || written >= size) {
        return {};
    }
    full.resize(written);
    return full;
}

std::wstring join(const std::wstring& directory, const std::wstring& name) {
    std::wstring path = directory;
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/') {
        path.push_back(L'\\');
    }
    path += name;
    return path;
}

bool path_exists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(long_path(path).c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    return GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND;
}

// Path-based checks race with a swap; after opening with
// FILE_FLAG_OPEN_REPARSE_POINT the attributes of the object actually held
// decide whether the handle is a plain file or directory.
bool plain_handle(HANDLE handle, bool directory) {
    BY_HANDLE_FILE_INFORMATION info{};
    return GetFileInformationByHandle(handle, &info) != FALSE &&
           (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
           ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == directory;
}

struct FileIdentity {
    DWORD volume = 0, high = 0, low = 0;
    bool known = false;
};
bool file_identity(HANDLE file, FileIdentity& identity) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file, &info)) return false;
    identity = {info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow, true};
    return true;
}
bool same_identity(const FileIdentity& left, const FileIdentity& right) {
    return left.known && right.known && left.volume == right.volume && left.high == right.high && left.low == right.low;
}
struct FileArtifact {
    FileIdentity identity;
    bool owned = false, removed = false, delete_requested = false;
    HANDLE deleting = INVALID_HANDLE_VALUE;
};
bool confirm_owned_removal(const std::wstring& path, FileArtifact& artifact, std::string& error) {
    const DWORD attributes = GetFileAttributesW(long_path(path).c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) { artifact.removed = true; return true; }
    } else {
        HANDLE current = CreateFileW(long_path(path).c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (current != INVALID_HANDLE_VALUE) {
            FileIdentity identity;
            const bool replaced = file_identity(current, identity) && !same_identity(identity, artifact.identity);
            CloseHandle(current);
            if (replaced) { artifact.removed = true; return true; } // Never delete the replacement.
        }
    }
    error = "the owned temporary file is awaiting confirmed filesystem deletion";
    return false;
}
bool remove_owned_artifact(const std::wstring& path, FileArtifact& artifact, std::string& error, bool& retryable) {
    if (!artifact.owned || artifact.removed) return true;
    if (!artifact.identity.known) { error = "temporary file ownership is unknown"; retryable = false; return false; }
    if (artifact.delete_requested && artifact.deleting == INVALID_HANDLE_VALUE)
        return confirm_owned_removal(path, artifact, error);
    if (artifact.deleting == INVALID_HANDLE_VALUE) {
        HANDLE file = CreateFileW(long_path(path).c_str(), DELETE | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const auto code = GetLastError();
            if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) { artifact.removed = true; return true; }
            error = "cannot open the owned temporary file for cleanup (error " + std::to_string(code) + ")";
            return false;
        }
        FileIdentity current;
        if (!plain_handle(file, false) || !file_identity(file, current) || !same_identity(current, artifact.identity)) {
            CloseHandle(file);
            error = "the temporary path no longer names this transfer's owned file";
            retryable = false;
            return false;
        }
        FILE_DISPOSITION_INFO disposition{TRUE};
        if (!SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition))) {
            const auto code = GetLastError(); CloseHandle(file);
            error = "cannot remove the owned temporary file (error " + std::to_string(code) + ")";
            return false;
        }
        artifact.deleting = file;
        artifact.delete_requested = true;
    }
    if (!CloseHandle(artifact.deleting)) { error = "cannot close the temporary file cleanup handle"; return false; }
    artifact.deleting = INVALID_HANDLE_VALUE;
    return confirm_owned_removal(path, artifact, error);
}

bool ensure_partial_directory(const std::wstring& parent, std::wstring& directory,
                              std::string* error) {
    directory = join(parent, kPartialDirectory);
    if (!CreateDirectoryW(long_path(directory).c_str(), nullptr) &&
        GetLastError() != ERROR_ALREADY_EXISTS) {
        if (error) {
            *error = "cannot create the partial directory (error " +
                     std::to_string(GetLastError()) + ")";
        }
        return false;
    }
    HANDLE handle = CreateFileW(long_path(directory).c_str(), FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        if (error) {
            *error = "the partial path is not a directory";
        }
        return false;
    }
    const bool plain = plain_handle(handle, true);
    CloseHandle(handle);
    if (!plain) {
        if (error) {
            *error = "the partial path is a reparse point";
        }
        return false;
    }
    return true;
}

std::wstring partial_file_name(const std::wstring& final_name) {
    const std::string text = wide_to_utf8(final_name);
    Sha256 hash;
    std::array<uint8_t, 32> digest{};
    if (text.empty() || !hash.ready() ||
        !hash.update(text.data(), text.size()) || !hash.finish(digest)) {
        return {};
    }
    static const wchar_t kHex[] = L"0123456789abcdef";
    std::wstring name;
    name.reserve(32 + 5);
    for (size_t i = 0; i < 16; ++i) {
        name.push_back(kHex[digest[i] >> 4]);
        name.push_back(kHex[digest[i] & 0x0F]);
    }
    name += L".part";
    return name;
}

bool ensure_directory(const std::wstring& path, std::string* error) {
    const std::wstring long_directory = long_path(path);
    const int result = SHCreateDirectoryExW(nullptr, long_directory.c_str(), nullptr);
    if (result == ERROR_SUCCESS || result == ERROR_ALREADY_EXISTS ||
        result == ERROR_FILE_EXISTS) {
        return true;
    }
    if (error) {
        *error = "cannot create the receive directory (error " + std::to_string(result) + ")";
    }
    return false;
}

bool free_space(const std::wstring& directory, uint64_t& bytes) {
    ULARGE_INTEGER available{};
    if (!GetDiskFreeSpaceExW(directory.c_str(), &available, nullptr, nullptr)) {
        return false;
    }
    bytes = available.QuadPart;
    return true;
}

bool valid_reserved_stem(const std::wstring& stem) {
    std::wstring upper = stem;
    for (wchar_t& c : upper) {
        c = static_cast<wchar_t>(std::towupper(c));
    }
    if (upper == L"CON" || upper == L"PRN" || upper == L"AUX" || upper == L"NUL") {
        return true;
    }
    if (upper.size() == 4 &&
        (upper.compare(0, 3, L"COM") == 0 || upper.compare(0, 3, L"LPT") == 0) &&
        upper[3] >= L'1' && upper[3] <= L'9') {
        return true;
    }
    return false;
}

std::wstring sanitize_wide(std::wstring name) {
    const size_t slash = name.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        name = name.substr(slash + 1);
    }
    std::wstring clean;
    clean.reserve(name.size());
    for (wchar_t c : name) {
        if (c < 0x20 || c == 0x7F) {
            continue;
        }
        if (c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'/' || c == L'\\' ||
            c == L'|' || c == L'?' || c == L'*') {
            clean.push_back(L'_');
            continue;
        }
        clean.push_back(c);
    }
    while (!clean.empty() && (clean.back() == L' ' || clean.back() == L'.')) {
        clean.pop_back();
    }
    if (clean.empty()) {
        clean = L"file";
    }
    if (clean.size() > kMaxReceiveNameChars) {
        // Keep the extension when the stem has to be cut; a received file
        // without it no longer opens with the right program.
        std::wstring extension;
        const size_t dot = clean.find_last_of(L'.');
        if (dot != std::wstring::npos && dot != 0 &&
            clean.size() - dot <= kMaxReceiveNameChars / 2) {
            extension = clean.substr(dot);
        }
        size_t cut = kMaxReceiveNameChars - extension.size();
        // Never split a surrogate pair; the name would not round-trip through
        // the API as UTF-16.
        if (cut > 0 && clean[cut - 1] >= 0xD800 && clean[cut - 1] <= 0xDBFF) {
            --cut;
        }
        clean.resize(cut);
        while (!clean.empty() && (clean.back() == L' ' || clean.back() == L'.')) {
            clean.pop_back();
        }
        clean += extension;
    }
    if (clean.empty()) {
        clean = L"file";
    }
    std::wstring stem = clean;
    const size_t dot = clean.find_last_of(L'.');
    if (dot != std::wstring::npos && dot != 0) {
        stem = clean.substr(0, dot);
    }
    if (valid_reserved_stem(stem)) {
        clean.insert(clean.begin(), L'_');
    }
    return clean;
}

// Walks the relative directory one component at a time. Existing components
// must be plain directories; nothing is created through a reparse point.
bool ensure_subdirectory_chain(const std::wstring& root, const std::wstring& relative,
                               std::wstring& final_directory, std::string* error) {
    final_directory = root;
    size_t start = 0;
    while (start < relative.size()) {
        const size_t slash = relative.find(L'/', start);
        const std::wstring part =
            relative.substr(start, slash == std::wstring::npos ? std::wstring::npos
                                                               : slash - start);
        const std::wstring next = join(final_directory, part);
        DWORD attributes = GetFileAttributesW(long_path(next).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            if (!CreateDirectoryW(long_path(next).c_str(), nullptr) &&
                GetLastError() != ERROR_ALREADY_EXISTS) {
                if (error) {
                    *error = "cannot create the receive directory (error " +
                             std::to_string(GetLastError()) + ")";
                }
                return false;
            }
            attributes = GetFileAttributesW(long_path(next).c_str());
        }
        if (attributes == INVALID_FILE_ATTRIBUTES ||
            (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            if (error) {
                *error = "the receive path crosses a file named " + wide_to_utf8(part);
            }
            return false;
        }
        if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            if (error) {
                *error = "the receive path is a reparse point";
            }
            return false;
        }
        final_directory = next;
        if (slash == std::wstring::npos) {
            break;
        }
        start = slash + 1;
    }
    return true;
}

struct Sidecar {
    uint64_t size = 0;
    std::array<uint8_t, 32> digest{};
    std::array<uint8_t, 16> generation{};
};

bool read_sidecar(const std::wstring& path, Sidecar& sidecar, FileIdentity* identity = nullptr) {
    HANDLE file = CreateFileW(long_path(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    if (!plain_handle(file, false)) {
        CloseHandle(file);
        return false;
    }
    std::array<uint8_t, kSidecarBytes> bytes{};
    DWORD read = 0;
    const bool identified = !identity || file_identity(file, *identity);
    const bool ok = identified && ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read,
                             nullptr) != FALSE &&
                    (read == bytes.size() || read == kLegacySidecarBytes);
    CloseHandle(file);
    if (!ok || std::memcmp(bytes.data(), kSidecarMagic, sizeof(kSidecarMagic)) != 0 ||
        (bytes[sizeof(kSidecarMagic)] != 1 && bytes[sizeof(kSidecarMagic)] != kSidecarVersion) ||
        (bytes[sizeof(kSidecarMagic)] == 1 && read != kLegacySidecarBytes) ||
        (bytes[sizeof(kSidecarMagic)] == kSidecarVersion && read != kSidecarBytes)) {
        return false;
    }
    size_t cursor = sizeof(kSidecarMagic) + 1;
    sidecar.size = 0;
    for (int i = 0; i < 8; ++i) {
        sidecar.size |= static_cast<uint64_t>(bytes[cursor + i]) << (8 * i);
    }
    cursor += 8;
    std::memcpy(sidecar.digest.data(), bytes.data() + cursor, sidecar.digest.size());
    if (read == kSidecarBytes) std::memcpy(sidecar.generation.data(), bytes.data() + kLegacySidecarBytes, sidecar.generation.size());
    return true;
}

bool write_sidecar(const std::wstring& path, uint64_t size,
                   const std::array<uint8_t, 32>& digest, const std::array<uint8_t, 16>& generation,
                   FileIdentity* identity = nullptr, bool* owned = nullptr) {
    HANDLE file = CreateFileW(long_path(path).c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    if (!plain_handle(file, false)) {
        CloseHandle(file);
        return false;
    }
    if (owned) *owned = true;
    if (identity && !file_identity(file, *identity)) { CloseHandle(file); return false; }
    std::array<uint8_t, kSidecarBytes> bytes{};
    std::memcpy(bytes.data(), kSidecarMagic, sizeof(kSidecarMagic));
    size_t cursor = sizeof(kSidecarMagic);
    bytes[cursor++] = kSidecarVersion;
    for (int i = 0; i < 8; ++i) {
        bytes[cursor++] = static_cast<uint8_t>(size >> (8 * i));
    }
    std::memcpy(bytes.data() + cursor, digest.data(), digest.size());
    std::memcpy(bytes.data() + kLegacySidecarBytes, generation.data(), generation.size());
    DWORD written = 0;
    const bool ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written,
                              nullptr) != FALSE &&
                    written == bytes.size() && FlushFileBuffers(file) != FALSE;
    CloseHandle(file);
    return ok;
}

}  // namespace

std::string sanitize_received_name(const std::string& utf8_name) {
    const std::wstring wide = utf8_to_wide(utf8_name);
    if (wide.empty()) {
        return "file";
    }
    const std::string name = wide_to_utf8(sanitize_wide(wide));
    return name.empty() ? "file" : name;
}

bool sanitize_received_directory(const std::string& utf8_path, std::string& sanitized) {
    sanitized.clear();
    if (utf8_path.empty()) {
        return true;
    }
    if (utf8_path.size() > kMaxFileRelativePathBytes) {
        return false;
    }
    const std::wstring wide = utf8_to_wide(utf8_path);
    if (wide.empty() || wide.front() == L'/' || wide.back() == L'/' ||
        wide.find(L'\\') != std::wstring::npos ||
        wide.find(L':') != std::wstring::npos) {
        return false;
    }
    std::vector<std::wstring> parts;
    size_t start = 0;
    while (start <= wide.size()) {
        const size_t end = wide.find(L'/', start);
        const size_t stop = end == std::wstring::npos ? wide.size() : end;
        std::wstring part = wide.substr(start, stop - start);
        if (part.empty() || part == L"." || part == L"..") {
            return false;
        }
        part = sanitize_wide(std::move(part));
        if (part.empty() || part == L"." || part == L"..") {
            return false;
        }
        // The reserved name holds half-received files; a transfer must not
        // place its own directories or files there.
        if (_wcsicmp(part.c_str(), kPartialDirectory) == 0) {
            return false;
        }
        parts.push_back(std::move(part));
        if (parts.size() > kMaxReceivePathDepth) {
            return false;
        }
        if (end == std::wstring::npos) {
            break;
        }
        start = end + 1;
    }
    std::wstring joined;
    for (const std::wstring& part : parts) {
        if (!joined.empty()) {
            joined.push_back(L'/');
        }
        joined += part;
    }
    sanitized = wide_to_utf8(joined);
    return !sanitized.empty() && sanitized.size() <= kMaxFileRelativePathBytes;
}

bool create_receive_directory(const std::string& root, const std::string& relative,
                              std::string* error) {
    std::string safe;
    if (relative.empty() || !sanitize_received_directory(relative, safe) || safe != relative) {
        if (error) *error = "the receive directory path is not usable";
        return false;
    }
    const auto directory = absolute_path(utf8_to_wide(root));
    const DWORD attributes = directory.empty() ? INVALID_FILE_ATTRIBUTES :
        GetFileAttributesW(long_path(directory).c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        if (error) *error = "the receive root is not a plain directory";
        return false;
    }
    std::wstring created;
    return ensure_subdirectory_chain(directory, utf8_to_wide(safe), created, error);
}

std::string default_receive_directory() {
    PWSTR downloads = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DEFAULT, nullptr,
                                       &downloads)) &&
        downloads != nullptr) {
        std::wstring directory(downloads);
        CoTaskMemFree(downloads);
        directory += L"\\chast";
        return wide_to_utf8(directory);
    }
    return {};
}

namespace {
bool read_cancelled(const std::function<bool()>& cancelled, std::string* error) {
    if (!cancelled) return false;
    try { if (!cancelled()) return false; }
    catch (...) { if (error) *error = "file read cancellation check failed"; return true; }
    if (error) *error = "file reading was cancelled";
    return true;
}
}

struct FileReader::Impl {
    HANDLE file = INVALID_HANDLE_VALUE;
    std::unique_ptr<Sha256> hash;
    std::mutex operation;
    std::atomic<bool> retired{false};
    bool source_mode = false;
    bool source_retained = false;
    FileSourceObserver source_observer;
    std::shared_ptr<IObservedFileObject> original_source;
    EVP_MD_CTX* source_hash = nullptr;
    std::atomic<bool> source_closed{false};
    FileSourceIntent source_intent;
    FileSourceResult source_result;
    uint64_t source_sequence = 0, source_position = 0, source_size = 0, source_hashed = 0, source_reads = 0;
    bool source_pending = false, source_authorized = false, source_veto = false;
    bool source_bound = false, source_hash_started = false, source_hash_finished = false, source_eof = false, source_hash_returned = false;
    std::array<uint8_t,32> source_digest{};
    std::string source_error;
    std::shared_ptr<detail::FileCleanupResult> result = std::make_shared<detail::FileCleanupResult>();
    struct Call {
        Impl& state;
        explicit Call(Impl& value) : state(value) {
            std::lock_guard lock(state.result->mutex);
            state.result->status.in_progress = true; state.result->status.calls_drained = false;
        }
        ~Call() {
            std::lock_guard lock(state.result->mutex);
            state.result->status.in_progress = false; state.result->status.calls_drained = true;
        }
    };
    ~Impl() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); EVP_MD_CTX_free(source_hash); }
    bool legacy_cancelled(const std::function<bool()>& cancelled, std::string* error) const {
        if (!retired && !read_cancelled(cancelled, error) && !retired) return false;
        if (retired && error) *error = "the source file is closed";
        return true;
    }
    bool source_prefix(EVP_MD_CTX* context, std::array<uint8_t,32>& digest) {
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> copy(EVP_MD_CTX_new(), EVP_MD_CTX_free); unsigned length = 0;
        return copy && context && EVP_MD_CTX_copy_ex(copy.get(), context) == 1 && EVP_DigestFinal_ex(copy.get(), digest.data(), &length) == 1 && length == digest.size();
    }
    FileSourceCallStatus source_status_locked() const {
        FileSourceCallStatus s; s.binding = source_observer.binding; s.observed = source_mode; s.ordinary_closed = source_closed;
        s.sequence = source_sequence; s.position = source_position; s.hashed = source_hashed; s.returned_reads = source_reads;
        s.calls_drained = true; s.effects_known = !source_pending; s.bound = source_bound; s.hash_started = source_hash_started;
        s.hash_finished = source_hash_finished; s.hash_returned = source_hash_returned; s.hash_released = source_hash == nullptr;
        s.source_released = !original_source; s.digest = source_digest; s.error = source_error; return s;
    }
    FileSourceCallStatus source_status() {
        std::unique_lock lock(operation, std::try_to_lock); if (lock.owns_lock()) return source_status_locked();
        FileSourceCallStatus s; s.binding = source_observer.binding; s.observed = source_mode; s.ordinary_closed = source_closed; s.calling = true; return s;
    }
    FileCleanupStatus observed_source_status() {
        const auto source = source_status(); FileCleanupStatus s; s.observed = source.observed; s.resource = "file_source";
        s.transfer_id = source.binding.request.transfer_id; s.name = sanitize_received_name(wide_to_utf8(source.binding.request.final_leaf));
        s.cleanup_requested = source.ordinary_closed; s.in_progress = source.calling; s.calls_drained = source.calls_drained;
        s.hash_closed = source.hash_released; s.file_closed = source.source_released && source_observer.native_verified && source_observer.native_verified();
        s.artifacts_resolved = true; s.disposition = FileCleanupDisposition::NoFiles; s.error = source.error; return s;
    }
    template<class F> bool source_call(FileSourceApi api, uint64_t offset, uint32_t requested, F&& execute, std::string* error) {
        if (!source_retained || source_pending || source_sequence == UINT64_MAX || (api != FileSourceApi::Release && source_closed)) { if (error) *error = "original source ordinary admission is closed"; return false; }
        FileSourceNativeEvidence before; const bool native = api == FileSourceApi::Read || api == FileSourceApi::HashChunk || api == FileSourceApi::Seek;
        if (native && (!source_observer.native_evidence || !source_observer.native_evidence(before, &source_error))) { source_closed = true; if (error) *error = source_error; return false; }
        source_intent = {source_observer.binding.object, ++source_sequence, native ? before.sequence+1 : 0, native ? before.handle : 0,
            offset, requested, api, api == FileSourceApi::Release};
        source_pending = true; source_authorized = source_veto = false; source_result = {};
        try { source_authorized = source_observer.prepare(source_intent); } catch (...) {}
        if (!source_authorized || (api != FileSourceApi::Release && source_closed)) {
            try { source_veto = source_observer.not_submitted(source_intent); } catch (...) {} source_authorized = false;
            source_closed = true; source_error = "original source operation was not submitted"; if (error) *error = source_error; return false;
        }
        source_result.sequence = source_sequence; source_result.api = api;
        try { execute(source_result); } catch (...) { source_result.success = false; source_result.error = "original source operation failed before its result returned"; }
        source_result.hashed = source_hashed; source_result.position = source_position; source_result.digest = source_digest;
        if (source_result.error.size() > 1024) source_result.error.resize(1024); for (auto& c : source_result.error) if (!c) c = '?';
        bool saved = false; try { saved = source_observer.complete(source_result); } catch (...) {}
        if (saved) source_pending = false;
        if (!saved || !source_result.success) { source_closed = true; source_error = !saved ? "original source result was not acknowledged" :
            source_result.error.empty() ? "original source operation failed" : source_result.error; }
        else source_error.clear();
        if (error) *error = source_error; return saved && source_result.success;
    }
    bool source_native_return(FileSourceResult& r) {
        FileSourceNativeEvidence n; std::string error;
        if (!source_observer.native_evidence(n, &error)) { r.error = error; return false; }
        if (n.sequence != source_intent.native_sequence) { r.error = "original source native operation was not observed"; return false; }
        r.native = std::move(n); source_position = r.native.position; return true;
    }
    bool close_source(std::string* error) {
        source_closed = true; std::unique_lock lock(operation, std::try_to_lock);
        if (!lock.owns_lock()) { if (error) *error = "original source call is still in flight"; return false; }
        if (!source_retained) { original_source.reset(); if (error) error->clear(); return true; }
        if (source_pending && source_authorized && !source_veto) { try { source_observer.complete(source_result); } catch (...) {} }
        bool reconciled = false; try { reconciled = source_observer.recover_cleanup(); } catch (...) {}
        if (!reconciled) { if (error) *error = "original source journal cannot reconcile its outcome"; return false; }
        source_pending = false; source_error.clear();
        if (!original_source && !source_hash) { if (error) error->clear(); return true; }
        return source_call(FileSourceApi::Release, 0, 0, [&](auto& r) { EVP_MD_CTX_free(source_hash); source_hash = nullptr; original_source.reset(); r.success = true; }, error);
    }
    bool close(std::string* error = nullptr, bool only_if_needed = false) {
        if (source_mode) return close_source(error);
        if (only_if_needed && retired) return false;
        // Cancel ordinary calls before trying their lock. A synchronous read
        // may be stalled; its original cleanup observation keeps this state
        // alive and retries Close after that call returns.
        retired = true;
        std::unique_lock lock(operation, std::try_to_lock);
        if (!lock.owns_lock()) {
            std::lock_guard result_lock(result->mutex);
            auto& status = result->status;
            status.cleanup_requested = true;
            ++status.cleanup_attempts;
            status.error = "source read/hash call is still in flight";
            if (error) *error = status.error;
            return false;
        }
        { std::lock_guard result_lock(result->mutex); if (result->status.complete()) { if (error) error->clear(); return true; } }
        Call call(*this);
        std::string detail;
        if (file != INVALID_HANDLE_VALUE) {
            if (CloseHandle(file)) file = INVALID_HANDLE_VALUE;
            else detail = "cannot close the source file";
        }
        const bool hash_closed = !hash || hash->close();
        if (!hash_closed && detail.empty()) detail = "cannot close the source hash provider";
        std::lock_guard result_lock(result->mutex);
        auto& status = result->status;
        status.cleanup_requested = true; ++status.cleanup_attempts;
        status.file_closed = file == INVALID_HANDLE_VALUE; status.hash_closed = hash_closed;
        status.artifacts_resolved = true; status.disposition = FileCleanupDisposition::NoFiles;
        status.error = detail;
        if (error) *error = detail;
        return status.file_closed && hash_closed && detail.empty();
    }
};
FileReader::FileReader() : impl_(std::make_shared<Impl>()) {}
FileReader::~FileReader() { (void)impl_->close(nullptr, true); }
FileCleanupObservation FileReader::observe_cleanup() const {
    if (impl_->source_mode) return FileCleanupObservation([state = impl_] { return state->observed_source_status(); }, [state = impl_] { return state->close_source(nullptr); });
    return FileCleanupObservation(impl_->result, [state = impl_] { return state->close(); });
}
FileSourceCallObservation FileReader::observe_source() const {
    if (!impl_->source_mode) return {}; FileSourceCallObservation o; const auto state = impl_;
    o.read = [state] { return state->source_status(); }; o.close_admission = [state] { state->source_closed = true; };
    o.retry = [state] { return state->close_source(nullptr); }; return o;
}
std::unique_ptr<FileReader> FileReader::open_observed(std::shared_ptr<IObservedFileObject> original, FileSourceObserver observer,
    std::string* error, FileCleanupObservation* cleanup) {
    if (error) error->clear();
    if (!original || !observer.retain_original || !observer.accept_file || !observer.native_evidence || !observer.native_verified ||
        !observer.prepare || !observer.not_submitted || !observer.complete || !observer.recover_cleanup) { if (error) *error = "source reader lacks its original file and durable callbacks"; return {}; }
    auto reader = std::unique_ptr<FileReader>(new FileReader()); auto& state = *reader->impl_;
    state.source_mode = true; state.source_observer = std::move(observer); state.original_source = std::move(original);
    std::lock_guard operation(state.operation);
    if (cleanup) *cleanup = reader->observe_cleanup(); bool retained = false;
    try { retained = state.source_observer.retain_original(reader->observe_source()); } catch (...) {}
    if (!retained) { state.source_closed = true; state.original_source.reset(); if (error) *error = "original source reader retention was not acknowledged"; return {}; }
    state.source_retained = true;
    if (!state.source_observer.accept_file(state.original_source, error)) { state.source_closed = true; return {}; }
    const auto status = state.original_source->status();
    const bool initialized = state.source_call(FileSourceApi::Bind, 0, 0, [&](auto& r) {
        if (!state.source_observer.native_evidence(r.native, &r.error)) return;
        r.success = state.original_source->ready() && status.mode == FileObjectMode::Source && status.object_id == state.source_observer.binding.file_object &&
            r.native.acknowledged && r.native.succeeded && r.native.position == 0 && r.native.length <= kMaxFileTransferBytes;
        if (r.success) { state.source_bound = true; state.source_size = r.native.length; state.source_position = r.native.position; }
    }, error);
    return initialized && !state.source_closed ? std::move(reader) : std::unique_ptr<FileReader>{};
}
std::unique_ptr<FileReader> FileReader::open(const std::string& path, std::string* error,
    FileCleanupObservation* cleanup, uint32_t transfer_id, bool hashing, const std::function<bool()>& cancelled) {
    auto reader = std::unique_ptr<FileReader>(new FileReader());
    auto& state = *reader->impl_;
    state.result->status.observed = true;
    state.result->status.resource = hashing ? "file_hash" : "file_source";
    state.result->status.transfer_id = transfer_id;
    state.result->status.name = sanitize_received_name(path);
    if (cleanup) *cleanup = reader->observe_cleanup();
    std::lock_guard operation(state.operation); Impl::Call call(state);
    if (read_cancelled(cancelled, error)) return {};
    const auto resolved = absolute_path(utf8_to_wide(path));
    if (resolved.empty()) { if (error) *error = "the file path is not usable"; return {}; }
    state.file = CreateFileW(long_path(resolved).c_str(), GENERIC_READ,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (state.file == INVALID_HANDLE_VALUE) {
        if (error) *error = "cannot open " + path + " (error " + std::to_string(GetLastError()) + ")";
        return {};
    }
    if (!plain_handle(state.file, false)) { if (error) *error = "the source is not a regular file"; return {}; }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(state.file, &size) || size.QuadPart < 0 || static_cast<uint64_t>(size.QuadPart) > kMaxFileTransferBytes) {
        if (error) *error = "the source size is unavailable or past the protocol limit"; return {};
    }
    return reader;
}
bool FileReader::read(uint8_t* bytes, size_t capacity, size_t& received, std::string* error,
    const std::function<bool()>& cancelled) {
    received = 0;
    std::lock_guard operation(impl_->operation);
    if (impl_->source_mode) {
        auto& state = *impl_;
        if (!state.source_bound || !state.source_hash_finished || state.source_closed || state.source_pending || !state.original_source ||
            read_cancelled(cancelled, error)) { if (error && error->empty()) *error = "original source read is closed or has no confirmed hash"; return false; }
        if (!capacity) { if (error) error->clear(); return true; }
        if (!bytes) { if (error) *error = "source read requires an output buffer"; return false; }
        const auto bounded = std::min<size_t>(capacity, kIoChunk); std::vector<uint8_t> original(bounded);
        const bool observed = state.source_call(FileSourceApi::Read, state.source_position, static_cast<uint32_t>(bounded), [&](auto& r) {
            size_t got = 0; const bool read = state.original_source->read(original, got, &r.error);
            if (!state.source_native_return(r)) return;
            r.success = read && got == r.native.transferred && state.source_position <= state.source_size && !state.source_closed && !read_cancelled(cancelled, &r.error);
            if (r.success) { r.count = got; r.eof = got == 0; }
        }, error);
        if (!observed || state.source_closed || read_cancelled(cancelled, error)) return false;
        received = static_cast<size_t>(state.source_result.count); std::copy_n(original.begin(), received, bytes); ++state.source_reads;
        if (error) error->clear(); return true;
    }
    if (impl_->retired || impl_->file == INVALID_HANDLE_VALUE) { if (error) *error = "the source file is closed"; return false; }
    Impl::Call call(*impl_);
    if (impl_->legacy_cancelled(cancelled, error)) return false;
    DWORD got = 0;
    const auto bounded = static_cast<DWORD>(std::min<size_t>(capacity, kIoChunk));
    if ((bounded && !bytes) || !ReadFile(impl_->file, bytes, bounded, &got, nullptr)) {
        if (error) *error = "cannot read the source file (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    if (impl_->legacy_cancelled(cancelled, error)) return false;
    received = got;
    return true;
}
bool FileReader::seek(uint64_t offset, std::string* error) {
    std::lock_guard operation(impl_->operation);
    if (impl_->source_mode) {
        auto& state = *impl_;
        if (!state.source_bound || state.source_closed || state.source_pending || !state.original_source || offset > state.source_size) {
            if (error) *error = "original source seek exceeds its confirmed file or ordinary admission"; return false;
        }
        return state.source_call(FileSourceApi::Seek, offset, 0, [&](auto& r) {
            const bool moved = state.original_source->seek(offset, &r.error);
            if (!state.source_native_return(r)) return; r.success = moved && r.native.position == offset && !state.source_closed;
        }, error) && !state.source_closed;
    }
    if (impl_->retired || impl_->file == INVALID_HANDLE_VALUE || offset > kMaxFileTransferBytes) {
        if (error) *error = "the source file cannot seek to that offset"; return false;
    }
    Impl::Call call(*impl_);
    LARGE_INTEGER position{}; position.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(impl_->file, position, nullptr, FILE_BEGIN)) {
        if (error) *error = "cannot seek in the source file"; return false;
    }
    return !impl_->legacy_cancelled({}, error);
}
bool FileReader::hash(uint64_t& size, std::array<uint8_t, 32>& digest, std::string* error,
    const std::function<bool()>& cancelled) {
    size = 0; digest.fill(0);
    std::lock_guard operation(impl_->operation);
    if (impl_->source_mode) {
        auto& state = *impl_;
        if (!state.source_bound || state.source_closed || state.source_pending || !state.original_source || state.source_hash_started || read_cancelled(cancelled, error)) {
            if (error && error->empty()) *error = "original source hash is unavailable or already consumed"; return false;
        }
        std::vector<uint8_t> original(kIoChunk);
        if (state.source_position && !state.source_call(FileSourceApi::Seek, 0, 0, [&](auto& r) {
            const bool moved = state.original_source->seek(0, &r.error); if (!state.source_native_return(r)) return;
            r.success = moved && r.native.position == 0 && !state.source_closed;
        }, error)) return false;
        if (!state.source_call(FileSourceApi::HashStart, 0, 0, [&](auto& r) {
            std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
            std::array<uint8_t,32> prefix{};
            if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1 || !state.source_prefix(context.get(), prefix)) {
                r.error = "cannot initialize the original source hash"; return;
            }
            state.source_hash = context.release(); state.source_hash_started = true; state.source_digest = prefix; r.success = true;
        }, error)) return false;
        for (;;) {
            if (state.source_closed || read_cancelled(cancelled, error)) { state.source_closed = true; return false; }
            const bool observed = state.source_call(FileSourceApi::HashChunk, state.source_position, static_cast<uint32_t>(original.size()), [&](auto& r) {
                // Commit a copied hash state only after its actual read and
                // prefix computation succeed. A failed allocation/query leaves
                // the original hash state unchanged, with no native read replay.
                std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> next(EVP_MD_CTX_new(), EVP_MD_CTX_free);
                if (!next || EVP_MD_CTX_copy_ex(next.get(), state.source_hash) != 1) { r.error = "cannot prepare the next original source hash state"; return; }
                size_t got = 0; const bool read = state.original_source->read(original, got, &r.error);
                if (!state.source_native_return(r)) return;
                if (!read || got != r.native.transferred || state.source_position > state.source_size || state.source_hashed > state.source_size - got ||
                    state.source_closed || read_cancelled(cancelled, &r.error)) return;
                std::array<uint8_t,32> prefix{};
                if (EVP_DigestUpdate(next.get(), original.data(), got) != 1 || !state.source_prefix(next.get(), prefix)) { r.error = "original source hash update failed"; return; }
                EVP_MD_CTX_free(state.source_hash); state.source_hash = next.release(); state.source_hashed += got; state.source_digest = prefix;
                state.source_eof = got == 0; r.count = got; r.eof = state.source_eof; r.success = true;
            }, error);
            if (!observed || state.source_closed) return false; if (state.source_eof) break;
        }
        if (!state.source_call(FileSourceApi::HashFinish, 0, 0, [&](auto& r) {
            std::array<uint8_t,32> final{};
            if (state.source_hashed != state.source_size || !state.source_prefix(state.source_hash, final) || final != state.source_digest) {
                r.error = "original source size or final hash could not be verified"; return;
            }
            state.source_hash_finished = true; r.success = true;
        }, error) || state.source_closed || read_cancelled(cancelled, error)) return false;
        size = state.source_hashed; digest = state.source_digest; state.source_hash_returned = true; if (error) error->clear(); return true;
    }
    if (impl_->retired || impl_->file == INVALID_HANDLE_VALUE) { if (error) *error = "the source file is closed"; return false; }
    Impl::Call call(*impl_);
    if (impl_->legacy_cancelled(cancelled, error)) return false;
    LARGE_INTEGER total{};
    if (!GetFileSizeEx(impl_->file, &total) || total.QuadPart < 0 || static_cast<uint64_t>(total.QuadPart) > kMaxFileTransferBytes) {
        if (error) *error = "the source size is unavailable or past the protocol limit"; return false;
    }
    if (impl_->hash && !impl_->hash->close()) {
        if (error) *error = "cannot close the previous source hash provider";
        return false;
    }
    LARGE_INTEGER beginning{};
    if (!SetFilePointerEx(impl_->file, beginning, nullptr, FILE_BEGIN)) {
        if (error) *error = "cannot seek to the beginning of the source file";
        return false;
    }
    impl_->hash = std::make_unique<Sha256>();
    if (!impl_->hash->ready()) { if (error) *error = "SHA-256 is unavailable"; return false; }
    std::vector<uint8_t> bytes(kIoChunk);
    uint64_t count = 0;
    for (;;) {
        if (impl_->legacy_cancelled(cancelled, error)) return false;
        DWORD got = 0;
        if (!ReadFile(impl_->file, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr)) {
            if (error) *error = "cannot read the source file"; return false;
        }
        if (!got) break;
        if (!impl_->hash->update(bytes.data(), got)) { if (error) *error = "SHA-256 failed"; return false; }
        count += got;
        if (count > kMaxFileTransferBytes) { if (error) *error = "the source grew past the protocol limit"; return false; }
    }
    if (impl_->legacy_cancelled(cancelled, error)) return false;
    std::array<uint8_t, 32> completed{};
    if (!impl_->hash->finish(completed)) { if (error) *error = "SHA-256 failed"; return false; }
    if (impl_->legacy_cancelled(cancelled, error)) return false;
    digest = completed; size = count;
    return true;
}
bool FileReader::close(std::string* error) { return impl_->close(error); }

bool sha256_file(const std::string& path, uint64_t& size, std::array<uint8_t, 32>& digest, std::string* error,
    const std::function<bool()>& cancelled, FileCleanupObservation* cleanup, uint32_t transfer_id) {
    size = 0; digest.fill(0);
    auto reader = FileReader::open(path, error, cleanup, transfer_id, true, cancelled);
    if (!reader) return false;
    uint64_t completed_size = 0; std::array<uint8_t, 32> completed{};
    const bool hashed = reader->hash(completed_size, completed, error, cancelled);
    std::string close_error;
    const bool closed = reader->close(&close_error);
    if (!closed) { if (error) *error = close_error; return false; }
    if (!hashed || read_cancelled(cancelled, error)) return false;
    size = completed_size; digest = completed;
    return true;
}

struct FileReceiver::Impl {
    std::wstring directory;
    std::wstring final_name;
    std::wstring final_path;
    std::wstring part_path;
    std::wstring sidecar_path;
    std::string name;
    uint64_t size = 0;
    uint64_t received = 0;
    bool overwrite = false;
    std::array<uint8_t, 32> digest{};
    std::array<uint8_t, 16> generation{};
    HANDLE file = INVALID_HANDLE_VALUE;
    std::unique_ptr<Sha256> hash;
    EVP_MD_CTX* observed_hash = nullptr;
    const bool observed_mode;
    const bool resumed_mode;
    std::shared_ptr<IResumedFileReceive> resumed_owner;
    std::shared_ptr<IObservedFileObject> original_file;
    FileReceiveObserver receive_observer;
    std::optional<FileReceiveCheckpoint> checkpoint_observation;
    std::atomic<bool> receive_closed{false};
    FileArtifact part, sidecar;
    bool keep_on_destroy = false, cleanup_requested = false, preserve = false;
    bool published = false, discard_required = false;
    std::function<bool()> cancelled;
    std::mutex operation;
    std::shared_ptr<detail::FileCleanupResult> result = std::make_shared<detail::FileCleanupResult>();
    explicit Impl(bool observed, bool resumed = false) : observed_mode(observed), resumed_mode(resumed) {
        if (resumed) return;
        if (!observed) hash = std::make_unique<Sha256>();
        else { observed_hash = EVP_MD_CTX_new(); if (observed_hash && EVP_DigestInit_ex(observed_hash, EVP_sha256(), nullptr) != 1) {
            EVP_MD_CTX_free(observed_hash); observed_hash = nullptr;
        } }
    }
    bool hash_ready() const { return observed_mode ? observed_hash != nullptr : hash && hash->ready(); }
    bool hash_update(const uint8_t* bytes, size_t size) { return observed_mode ? observed_hash && EVP_DigestUpdate(observed_hash, bytes, size) == 1 : hash->update(bytes, size); }
    bool hash_finish(std::array<uint8_t, 32>& digest) {
        if (!observed_mode) return hash->finish(digest); unsigned length = 0;
        return observed_hash && EVP_DigestFinal_ex(observed_hash, digest.data(), &length) == 1 && length == digest.size();
    }
    bool hash_close() {
        if (!observed_mode) return !hash || hash->close(); EVP_MD_CTX_free(observed_hash); observed_hash = nullptr; return true;
    }
    void close_receive_admission() {
        receive_closed = true; if (resumed_owner) resumed_owner->close_admission(); std::shared_ptr<IObservedFileObject> file;
        { std::lock_guard lock(result->mutex); file = original_file; } if (file) file->close_admission();
    }
    FileCleanupStatus observed_status() const {
        FileCleanupStatus status; { std::lock_guard lock(result->mutex); status = result->status; }
        const bool verified = receive_observer.file_verified && receive_observer.file_verified();
        status.file_closed = status.artifacts_resolved = verified;
        if (status.cleanup_requested) {
            status.disposition = verified ? (receive_observer.file_opened && receive_observer.file_opened() ? FileCleanupDisposition::Removed : FileCleanupDisposition::NoFiles) : FileCleanupDisposition::Unknown;
            status.error = verified && status.hash_closed ? std::string{} : "original staging file/call cleanup remains pending";
        }
        return status;
    }
    FileCleanupStatus resumed_status() const {
        auto status = resumed_owner ? resumed_owner->cleanup_status() : FileCleanupStatus{};
        std::lock_guard lock(result->mutex);
        status.cleanup_requested = status.cleanup_requested || result->status.cleanup_requested;
        status.cleanup_attempts = result->status.cleanup_attempts;
        status.calls_drained = status.calls_drained && result->status.calls_drained;
        status.in_progress = status.in_progress || result->status.in_progress;
        return status;
    }
    struct Call {
        Impl& impl;
        explicit Call(Impl& value) : impl(value) {
            std::lock_guard lock(impl.result->mutex);
            impl.result->status.calls_drained = false; impl.result->status.in_progress = true;
        }
        ~Call() {
            std::lock_guard lock(impl.result->mutex);
            impl.result->status.calls_drained = true; impl.result->status.in_progress = false;
        }
    };
    ~Impl() {
        EVP_MD_CTX_free(observed_hash);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        if (part.deleting != INVALID_HANDLE_VALUE) CloseHandle(part.deleting);
        if (sidecar.deleting != INVALID_HANDLE_VALUE) CloseHandle(sidecar.deleting);
    }
    bool is_cancelled() const {
        if (receive_closed) return true;
        try { return cancelled && cancelled(); } catch (...) { return true; }
    }
    bool valid_resume(std::string& error, bool& retryable) {
        HANDLE opened = CreateFileW(long_path(part_path).c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (opened == INVALID_HANDLE_VALUE) { error = "cannot verify the preserved partial file"; return false; }
        FileIdentity identity; LARGE_INTEGER length{};
        const bool valid = plain_handle(opened, false) && file_identity(opened, identity) &&
            same_identity(identity, part.identity) && GetFileSizeEx(opened, &length) &&
            length.QuadPart >= 0 && static_cast<uint64_t>(length.QuadPart) <= size;
        CloseHandle(opened);
        if (!valid) { error = "the preserved partial file no longer matches its owned resume state"; retryable = false; return false; }
        Sidecar metadata; FileIdentity metadata_identity;
        if (!read_sidecar(sidecar_path, metadata, &metadata_identity)) { error = "cannot verify the preserved resume sidecar"; return false; }
        if (!same_identity(metadata_identity, sidecar.identity) || metadata.size != size || metadata.digest != digest ||
            metadata.generation != generation) {
            error = "the resume sidecar no longer belongs to this transfer"; retryable = false; return false;
        }
        return true;
    }
    bool remove_pair(std::string& error, bool& retryable) {
        if (sidecar.deleting != INVALID_HANDLE_VALUE || sidecar.delete_requested) {
            return remove_owned_artifact(sidecar_path, sidecar, error, retryable);
        }
        if (!sidecar.owned || sidecar.removed) {
            if (part.owned && !part.removed) { error = "the partial file has no verified cleanup claim"; retryable = false; return false; }
            return true;
        }
        // Hold the sidecar against replacement or a new generation's write
        // throughout both deletions. A restarted transfer changes this nonce
        // even when CREATE_ALWAYS preserves the same filesystem file ID.
        HANDLE claim = CreateFileW(long_path(sidecar_path).c_str(), GENERIC_READ | DELETE,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (claim == INVALID_HANDLE_VALUE) {
            const auto code = GetLastError();
            if ((code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) && (part.removed || !path_exists(part_path))) {
                part.removed = sidecar.removed = true; return true;
            }
            error = "cannot lock the transfer cleanup claim (error " + std::to_string(code) + ")";
            return false;
        }
        FileIdentity identity;
        std::array<uint8_t, kSidecarBytes> bytes{}; DWORD read = 0;
        const bool owned = plain_handle(claim, false) && file_identity(claim, identity) && same_identity(identity, sidecar.identity) &&
            ReadFile(claim, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) && read == bytes.size() &&
            std::memcmp(bytes.data(), kSidecarMagic, sizeof(kSidecarMagic)) == 0 && bytes[sizeof(kSidecarMagic)] == kSidecarVersion &&
            std::memcmp(bytes.data() + kLegacySidecarBytes, generation.data(), generation.size()) == 0;
        if (!owned) {
            CloseHandle(claim);
            error = "the cleanup claim belongs to another transfer generation or is unverified";
            retryable = false;
            return false;
        }
        if (!remove_owned_artifact(part_path, part, error, retryable)) { CloseHandle(claim); return false; }
        FILE_DISPOSITION_INFO disposition{TRUE};
        if (!SetFileInformationByHandle(claim, FileDispositionInfo, &disposition, sizeof(disposition))) {
            const auto code = GetLastError(); CloseHandle(claim);
            error = "cannot remove the transfer cleanup claim (error " + std::to_string(code) + ")";
            return false;
        }
        sidecar.deleting = claim;
        sidecar.delete_requested = true;
        return remove_owned_artifact(sidecar_path, sidecar, error, retryable);
    }
    bool cleanup_locked(bool keep_partial) {
        if (resumed_mode) {
            receive_closed = true; cleanup_requested = true;
            resumed_owner->close_admission(); const bool completed = resumed_owner->cleanup(nullptr);
            auto actual = resumed_owner->cleanup_status(); std::lock_guard lock(result->mutex);
            actual.cleanup_requested = true; actual.cleanup_attempts = result->status.cleanup_attempts + 1;
            actual.calls_drained = result->status.calls_drained; actual.in_progress = result->status.in_progress;
            result->status = std::move(actual); return completed;
        }
        if (observed_mode) {
            receive_closed = true; cleanup_requested = true; if (original_file) original_file->close_admission();
            const bool released = hash_close(); const bool verified = receive_observer.file_verified && receive_observer.file_verified();
            std::lock_guard lock(result->mutex); auto& status = result->status;
            status.cleanup_requested = true; ++status.cleanup_attempts; status.hash_closed = released;
            status.file_closed = status.artifacts_resolved = verified; status.error = verified ? std::string{} : "original staging file retirement remains pending";
            return released && verified;
        }
        if (!cleanup_requested) {
            cleanup_requested = true;
            preserve = keep_partial && !discard_required && !published;
        }
        std::string error;
        bool retryable = true;
        if (file != INVALID_HANDLE_VALUE) {
            const bool flushed = !preserve || FlushFileBuffers(file) != FALSE;
            if (!flushed) error = "cannot flush the preserved partial file";
            else if (!CloseHandle(file)) error = "cannot close the partial file";
            else file = INVALID_HANDLE_VALUE;
        }
        const bool hash_closed = hash_close();
        if (!hash_closed && error.empty()) error = "cannot close the file hash provider";
        bool resolved = false;
        FileCleanupDisposition disposition = published ? FileCleanupDisposition::Published : FileCleanupDisposition::Unknown;
        if (file == INVALID_HANDLE_VALUE && hash_closed) {
            if (preserve && part.owned) {
                resolved = valid_resume(error, retryable);
                if (resolved) disposition = FileCleanupDisposition::ResumePreserved;
            } else {
                resolved = remove_pair(error, retryable);
                if (resolved) disposition = published ? FileCleanupDisposition::Published :
                    (part.owned || sidecar.owned) ? FileCleanupDisposition::Removed : FileCleanupDisposition::NoFiles;
            }
        }
        std::lock_guard lock(result->mutex);
        auto& status = result->status;
        status.cleanup_requested = true;
        ++status.cleanup_attempts;
        status.file_closed = file == INVALID_HANDLE_VALUE && part.deleting == INVALID_HANDLE_VALUE && sidecar.deleting == INVALID_HANDLE_VALUE;
        status.hash_closed = hash_closed;
        status.artifacts_resolved = resolved;
        status.disposition = disposition;
        status.retryable = retryable;
        status.error = resolved && status.file_closed && hash_closed ? std::string{} :
            error.empty() ? "file receive cleanup remains pending" : error;
        return status.file_closed && hash_closed && resolved && status.error.empty();
    }
    bool cleanup(bool keep_partial, std::string* error = nullptr, bool only_if_needed = false) {
        std::lock_guard lock(operation);
        if (only_if_needed && cleanup_requested) return false;
        { std::lock_guard result_lock(result->mutex);
          if (result->status.complete()) { if (error) error->clear(); return true; } }
        Call call(*this);
        const bool completed = cleanup_locked(keep_partial);
        if (error) { std::lock_guard result_lock(result->mutex); *error = result->status.error; }
        return completed;
    }
};

namespace {

// 100 ns ticks between the FILETIME epoch (1601-01-01) and Unix time.
constexpr uint64_t kFileTimeUnixEpoch = 116444736000000000ull;

bool stat_file(const std::wstring& path, uint64_t& size, uint64_t& modified_time) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(long_path(path).c_str(), GetFileExInfoStandard, &data)) {
        return false;
    }
    ULARGE_INTEGER file_size{};
    file_size.LowPart = data.nFileSizeLow;
    file_size.HighPart = data.nFileSizeHigh;
    size = file_size.QuadPart;
    ULARGE_INTEGER stamp{};
    stamp.LowPart = data.ftLastWriteTime.dwLowDateTime;
    stamp.HighPart = data.ftLastWriteTime.dwHighDateTime;
    modified_time = stamp.QuadPart >= kFileTimeUnixEpoch
                        ? (stamp.QuadPart - kFileTimeUnixEpoch) / 10000000ull
                        : 0;
    return true;
}

// Walks the existing part of the relative directory without creating
// anything. A missing component or a component that is a file stops the walk:
// either way the destination cannot exist yet, and create() reports the
// details when the offer is accepted.
bool locate_existing_directory(const std::wstring& root, const std::string& relative,
                               std::wstring& directory) {
    directory = root;
    size_t start = 0;
    while (start < relative.size()) {
        const size_t slash = relative.find('/', start);
        const std::string part = relative.substr(
            start, slash == std::string::npos ? std::string::npos : slash - start);
        const std::wstring next = join(directory, utf8_to_wide(part));
        const DWORD attributes = GetFileAttributesW(long_path(next).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES ||
            (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
            (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            return false;
        }
        directory = next;
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    return true;
}

}  // namespace

bool inspect_receive_target(const FileReceiveOptions& options, FileReceiveTarget& target,
                            std::string* error) {
    target = FileReceiveTarget{};
    const std::wstring directory = absolute_path(utf8_to_wide(options.directory));
    if (directory.empty()) {
        if (error) {
            *error = "the receive directory is not usable";
        }
        return false;
    }
    std::string relative;
    if (!sanitize_received_directory(options.relative_path, relative)) {
        if (error) {
            *error = "the offered folder path is not usable";
        }
        return false;
    }
    std::wstring final_directory;
    if (!locate_existing_directory(directory, relative, final_directory)) {
        return true;
    }
    const std::wstring name = sanitize_wide(utf8_to_wide(options.name));
    const std::wstring full = join(final_directory, name);
    const DWORD attributes = GetFileAttributesW(long_path(full).c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            return true;
        }
        if (error) {
            *error = "cannot read the destination (error " + std::to_string(code) + ")";
        }
        return false;
    }
    target.exists = true;
    target.directory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!target.directory && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        // A stat failure only costs the prompt its hint; the overwrite itself
        // still has to work, so this is not an error.
        stat_file(full, target.size, target.modified_time);
    }
    return true;
}

FileCode resolve_receive_path(const std::string& root, const std::string& relative,
                              std::string& full_path, bool& is_directory,
                              std::string& error) {
    full_path.clear();
    is_directory = false;
    // The protocol layer already validated the wire path; this second pass is
    // the sandbox boundary, so it does not trust it.
    if (relative.size() > kMaxFileBrowserPathBytes ||
        relative.find('\\') != std::string::npos ||
        relative.find(':') != std::string::npos ||
        relative.find('\0') != std::string::npos) {
        error = "the path is not a plain relative path";
        return FileCode::Refused;
    }
    const std::wstring wide_root = utf8_to_wide(root);
    if (wide_root.empty()) {
        error = "the receive directory is not usable";
        return FileCode::Refused;
    }
    std::wstring current = wide_root;
    if (relative.empty()) {
        const DWORD attributes = GetFileAttributesW(long_path(wide_root).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            const DWORD code = GetLastError();
            if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
                error = "the receive directory does not exist";
                return FileCode::NotFound;
            }
            error = "cannot read the receive directory (error " + std::to_string(code) + ")";
            return FileCode::IoError;
        }
        if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            error = "the receive directory is not a plain directory";
            return FileCode::Refused;
        }
        is_directory = true;
    } else {
        size_t start = 0;
        size_t components = 0;
        for (;;) {
            const size_t slash = relative.find('/', start);
            const size_t length =
                slash == std::string::npos ? relative.size() - start : slash - start;
            if (++components > kMaxFileRelativeComponents) {
                error = "the path is too deep";
                return FileCode::Refused;
            }
            if (length == 0 || length > kMaxFileNameBytes ||
                (length == 1 && relative[start] == '.') ||
                (length == 2 && relative[start] == '.' && relative[start + 1] == '.')) {
                error = "a path component is not usable";
                return FileCode::Refused;
            }
            const std::wstring wide_part = utf8_to_wide(relative.substr(start, length));
            if (wide_part.empty()) {
                error = "a path component is not usable";
                return FileCode::Refused;
            }
            if (_wcsicmp(wide_part.c_str(), kPartialDirectory) == 0) {
                error = "the path is reserved for partial transfers";
                return FileCode::Refused;
            }
            current = join(current, wide_part);
            const DWORD attributes = GetFileAttributesW(long_path(current).c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES) {
                const DWORD code = GetLastError();
                if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
                    error = "no such file or directory";
                    return FileCode::NotFound;
                }
                error = "cannot read the path (error " + std::to_string(code) + ")";
                return FileCode::IoError;
            }
            if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                error = "the path crosses a reparse point";
                return FileCode::Refused;
            }
            const bool directory = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (!directory && slash != std::string::npos) {
                error = "a path component is not a directory";
                return FileCode::NotFound;
            }
            is_directory = directory;
            if (slash == std::string::npos) {
                break;
            }
            start = slash + 1;
        }
    }
    const std::wstring absolute = absolute_path(current);
    full_path = wide_to_utf8(absolute.empty() ? current : absolute);
    if (full_path.empty()) {
        error = "the path cannot be represented";
        return FileCode::Refused;
    }
    return FileCode::Ok;
}

namespace { bool valid_operation_name(const std::string& name); }

void list_receive_directory(const std::string& root, const std::string& relative,
                            FileListResult& result, std::string cursor, bool show_hidden) {
    result.entries.clear();
    result.truncated = false;
    result.next_cursor.clear();
    result.code = FileCode::Ok;
    result.reason.clear();
    if (!cursor.empty() && (cursor.size() <= 2 || (cursor[0] != 'd' && cursor[0] != 'f') ||
        cursor[1] != ':' || !valid_operation_name(cursor.substr(2)))) {
        result.code = FileCode::Refused;
        result.reason = "invalid directory continuation cursor";
        return;
    }
    FileListEntry after;
    if (!cursor.empty()) { after.directory = cursor[0] == 'd'; after.name = cursor.substr(2); }

    std::string directory;
    bool is_directory = false;
    std::string error;
    result.code = resolve_receive_path(root, relative, directory, is_directory, error);
    if (result.code != FileCode::Ok) {
        result.reason = error;
        return;
    }
    if (!is_directory) {
        result.code = FileCode::NotFound;
        result.reason = "the path is not a directory";
        return;
    }

    // FindFirstFile rather than std::filesystem so a reparse point can be
    // spotted from the enumeration data without resolving it.
    const std::wstring pattern = join(utf8_to_wide(directory), L"*");
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(long_path(pattern).c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND) {
            return;  // an empty directory
        }
        result.code = FileCode::IoError;
        result.reason = "cannot list the directory (error " + std::to_string(code) + ")";
        return;
    }

    auto& page = result.entries;
    page.reserve(kMaxFileListEntries + 1);
    do {
        const std::wstring name = data.cFileName;
        if (name == L"." || name == L".." ||
            (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            (!show_hidden && (data.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0)) {
            continue;
        }
        const std::string utf8_name = wide_to_utf8(name);
        // An entry the wire cannot carry would fail the whole answer, so it is
        // skipped like a reparse point.
        if (!valid_operation_name(utf8_name)) {
            continue;
        }
        FileListEntry entry;
        entry.name = utf8_name;
        entry.directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (!cursor.empty() && !file_list_entry_less(after, entry)) continue;
        if (!entry.directory) {
            ULARGE_INTEGER size{};
            size.LowPart = data.nFileSizeLow;
            size.HighPart = data.nFileSizeHigh;
            entry.size = size.QuadPart;
        }
        ULARGE_INTEGER stamp{};
        stamp.LowPart = data.ftLastWriteTime.dwLowDateTime;
        stamp.HighPart = data.ftLastWriteTime.dwHighDateTime;
        if (stamp.QuadPart >= kFileTimeUnixEpoch) {
            entry.modified_ms = (stamp.QuadPart - kFileTimeUnixEpoch) / 10000;
        }
        // Keep the smallest page plus one lookahead, regardless of the
        // filesystem's enumeration order or the directory's total size.
        if (page.size() < kMaxFileListEntries + 1) {
            page.push_back(std::move(entry));
            std::push_heap(page.begin(), page.end(), file_list_entry_less);
        } else if (file_list_entry_less(entry, page.front())) {
            std::pop_heap(page.begin(), page.end(), file_list_entry_less);
            page.back() = std::move(entry);
            std::push_heap(page.begin(), page.end(), file_list_entry_less);
        }
    } while (FindNextFileW(find, &data));
    const DWORD enumeration_error = GetLastError();
    FindClose(find);
    if (enumeration_error != ERROR_NO_MORE_FILES) {
        page.clear();
        result.code = FileCode::IoError;
        result.reason = "cannot finish listing the directory (error " + std::to_string(enumeration_error) + ")";
        return;
    }
    std::sort_heap(page.begin(), page.end(), file_list_entry_less);
    result.truncated = page.size() > kMaxFileListEntries;
    if (result.truncated) {
        page.pop_back();
        result.next_cursor = file_list_cursor(page.back());
    }
}

namespace {

bool valid_operation_name(const std::string& name) {
    return !name.empty() && name.size() <= kMaxFileNameBytes &&
           name.find('\0') == std::string::npos &&
           name.find('/') == std::string::npos &&
           name.find('\\') == std::string::npos &&
           name.find(':') == std::string::npos && name != "." && name != ".." &&
           !utf8_to_wide(name).empty();
}

FileCode map_operation_error(DWORD code, std::string& error) {
    switch (code) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
            error = "no such file or directory";
            return FileCode::NotFound;
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS:
            error = "an entry with that name already exists";
            return FileCode::Refused;
        case ERROR_DIR_NOT_EMPTY:
            error = "the folder is not empty";
            return FileCode::Refused;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
            error = "the host refused the change (error " + std::to_string(code) + ")";
            return FileCode::Refused;
        default:
            error = "the host's file system failed (error " + std::to_string(code) + ")";
            return FileCode::IoError;
    }
}

// A viewer can request the removal of a directory tree, so the preflight pass
// collects every entry first and refuses reparse points or read-only entries
// before deleting anything. A failure after that pass (a file opened by a
// local program, for example) can still leave the tree partially removed.
constexpr size_t kMaxRemoveTreeEntries = 200000;

FileCode remove_tree(const std::wstring& target, std::string& error) {
    std::vector<std::wstring> pending{target};
    std::vector<std::wstring> directories;
    std::vector<std::wstring> files;
    while (!pending.empty()) {
        const std::wstring directory = std::move(pending.back());
        pending.pop_back();
        directories.push_back(directory);
        const std::wstring pattern = join(directory, L"*");
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileW(long_path(pattern).c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) {
            const DWORD code = GetLastError();
            if (code == ERROR_FILE_NOT_FOUND) {
                continue;
            }
            error = "cannot list a folder for removal (error " + std::to_string(code) + ")";
            return FileCode::IoError;
        }
        bool listed = true;
        do {
            const std::wstring name = data.cFileName;
            if (name == L"." || name == L"..") {
                continue;
            }
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                error = "the folder contains a reparse point";
                listed = false;
                break;
            }
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0) {
                error = "the folder contains a read-only entry";
                listed = false;
                break;
            }
            if (files.size() + directories.size() >= kMaxRemoveTreeEntries) {
                error = "the folder holds too many entries to remove";
                listed = false;
                break;
            }
            std::wstring child = join(directory, name);
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                pending.push_back(std::move(child));
            } else {
                files.push_back(std::move(child));
            }
        } while (FindNextFileW(find, &data));
        const DWORD enumeration_error = GetLastError();
        FindClose(find);
        if (!listed) {
            return FileCode::Refused;
        }
        if (enumeration_error != ERROR_NO_MORE_FILES) {
            error = "cannot finish listing a folder for removal (error " +
                    std::to_string(enumeration_error) + ")";
            return FileCode::IoError;
        }
    }
    for (const std::wstring& file : files) {
        if (DeleteFileW(long_path(file).c_str())) {
            continue;
        }
        const DWORD code = GetLastError();
        if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND) {
            return map_operation_error(code, error);
        }
    }
    // Directories were discovered parent-first; removing them in reverse
    // order empties every child before its parent is touched.
    for (auto it = directories.rbegin(); it != directories.rend(); ++it) {
        if (RemoveDirectoryW(long_path(*it).c_str())) {
            continue;
        }
        const DWORD code = GetLastError();
        if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND) {
            return map_operation_error(code, error);
        }
    }
    return FileCode::Ok;
}

}  // namespace

FileCode apply_file_operation(const std::string& root, FileOperation op,
                              const std::string& path, const std::string& new_name,
                              std::string& error) {
    error.clear();
    if (path.empty() || path.size() > kMaxFileBrowserPathBytes) {
        error = "the path is not a plain relative path";
        return FileCode::Refused;
    }
    const size_t slash = path.rfind('/');
    const std::string parent =
        slash == std::string::npos ? std::string() : path.substr(0, slash);
    const std::string leaf = slash == std::string::npos ? path : path.substr(slash + 1);
    if (!valid_operation_name(leaf)) {
        error = "the entry name is not usable";
        return FileCode::Refused;
    }

    std::string parent_path;
    bool parent_is_directory = false;
    FileCode code =
        resolve_receive_path(root, parent, parent_path, parent_is_directory, error);
    if (code != FileCode::Ok) {
        return code;
    }
    if (!parent_is_directory) {
        error = "the parent path is not a directory";
        return FileCode::Refused;
    }
    const std::wstring wide_parent = utf8_to_wide(parent_path);
    const std::wstring wide_leaf = utf8_to_wide(leaf);
    if (wide_parent.empty() || wide_leaf.empty()) {
        error = "the entry name is not usable";
        return FileCode::Refused;
    }
    const std::wstring target = join(wide_parent, wide_leaf);

    switch (op) {
        case FileOperation::MakeDirectory:
            if (!CreateDirectoryW(long_path(target).c_str(), nullptr)) {
                return map_operation_error(GetLastError(), error);
            }
            return FileCode::Ok;
        case FileOperation::Rename: {
            if (!valid_operation_name(new_name)) {
                error = "the new name is not usable";
                return FileCode::Refused;
            }
            const std::wstring wide_new = utf8_to_wide(new_name);
            if (wide_new.empty()) {
                error = "the new name is not usable";
                return FileCode::Refused;
            }
            const DWORD attributes = GetFileAttributesW(long_path(target).c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES) {
                return map_operation_error(GetLastError(), error);
            }
            if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                error = "the path is a reparse point";
                return FileCode::Refused;
            }
            const std::wstring destination = join(wide_parent, wide_new);
            if (!MoveFileExW(long_path(target).c_str(), long_path(destination).c_str(),
                             MOVEFILE_WRITE_THROUGH)) {
                return map_operation_error(GetLastError(), error);
            }
            return FileCode::Ok;
        }
        case FileOperation::Remove: {
            const DWORD attributes = GetFileAttributesW(long_path(target).c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES) {
                return map_operation_error(GetLastError(), error);
            }
            if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                error = "the path is a reparse point";
                return FileCode::Refused;
            }
            if ((attributes & FILE_ATTRIBUTE_READONLY) != 0) {
                error = "the entry is read-only";
                return FileCode::Refused;
            }
            if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                if (!RemoveDirectoryW(long_path(target).c_str())) {
                    return map_operation_error(GetLastError(), error);
                }
            } else if (!DeleteFileW(long_path(target).c_str())) {
                return map_operation_error(GetLastError(), error);
            }
            return FileCode::Ok;
        }
        case FileOperation::RemoveTree: {
            const DWORD attributes = GetFileAttributesW(long_path(target).c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES) {
                return map_operation_error(GetLastError(), error);
            }
            if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                error = "the path is a reparse point";
                return FileCode::Refused;
            }
            if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                error = "the path is not a folder";
                return FileCode::Refused;
            }
            if ((attributes & FILE_ATTRIBUTE_READONLY) != 0) {
                error = "the entry is read-only";
                return FileCode::Refused;
            }
            return remove_tree(target, error);
        }
    }
    error = "the operation is not supported";
    return FileCode::Refused;
}

namespace {

std::string trim_share_root(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    const auto space = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    while (begin < end && space(text[begin])) {
        ++begin;
    }
    while (end > begin && space(text[end - 1])) {
        --end;
    }
    return text.substr(begin, end - begin);
}

bool absolute_share_path(const std::wstring& path) {
    if (path.size() >= 3 && std::iswalpha(static_cast<wint_t>(path[0])) &&
        path[1] == L':' && (path[2] == L'\\' || path[2] == L'/')) {
        return true;
    }
    return path.size() >= 2 && ((path[0] == L'\\' && path[1] == L'\\') ||
                                (path[0] == L'/' && path[1] == L'/'));
}

// A drive root is named after its letter; every other root after its final
// component. Aliases must not contain ':' because the wire path grammar
// reserves it for drive letters inside the viewer.
std::wstring share_base_name(const std::wstring& path) {
    if (path.size() == 3 && path[1] == L':' &&
        (path[2] == L'\\' || path[2] == L'/')) {
        return std::wstring(1, std::towupper(path[0]));
    }
    std::wstring clean = path;
    while (clean.size() > 1 && (clean.back() == L'\\' || clean.back() == L'/')) {
        clean.pop_back();
    }
    const size_t slash = clean.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        clean = clean.substr(slash + 1);
    }
    return clean;
}

std::string share_alias_with_index(const std::string& alias, unsigned index) {
    const std::wstring wide = utf8_to_wide(alias);
    const std::wstring suffix = L" (" + std::to_wstring(index) + L")";
    std::wstring truncated = wide;
    if (truncated.size() + suffix.size() > kMaxReceiveNameChars) {
        size_t cut = kMaxReceiveNameChars - suffix.size();
        if (cut > 0 && truncated[cut - 1] >= 0xD800 && truncated[cut - 1] <= 0xDBFF) {
            --cut;
        }
        truncated.resize(cut);
    }
    truncated += suffix;
    return wide_to_utf8(truncated);
}

bool share_name_taken(const std::vector<FileShareRoot>& shares, const std::string& name) {
    const std::wstring wide = utf8_to_wide(name);
    return std::any_of(shares.begin(), shares.end(), [&](const FileShareRoot& share) {
        return _wcsicmp(utf8_to_wide(share.name).c_str(), wide.c_str()) == 0;
    });
}

}  // namespace

std::vector<FileShareRoot> make_file_share_roots(const std::vector<std::string>& configured) {
    std::vector<FileShareRoot> shares;
    std::vector<std::wstring> seen_paths;
    for (const std::string& entry : configured) {
        if (shares.size() >= kMaxFileShares) {
            break;
        }
        const std::string text = trim_share_root(entry);
        const std::wstring wide = utf8_to_wide(text);
        if (wide.empty() || !absolute_share_path(wide)) {
            continue;
        }
        const std::wstring normalized = absolute_path(wide);
        if (normalized.empty()) {
            continue;
        }
        const bool duplicate = std::any_of(
            seen_paths.begin(), seen_paths.end(), [&](const std::wstring& seen) {
                return _wcsicmp(seen.c_str(), normalized.c_str()) == 0;
            });
        if (duplicate) {
            continue;
        }
        const std::wstring base = share_base_name(normalized);
        if (base.empty()) {
            continue;
        }
        const std::string alias = sanitize_received_name(wide_to_utf8(base));
        if (alias.empty() ||
            _wcsicmp(utf8_to_wide(alias).c_str(), kPartialDirectory) == 0) {
            continue;
        }
        std::string name = alias;
        for (unsigned index = 2; share_name_taken(shares, name); ++index) {
            name = share_alias_with_index(alias, index);
            if (index > kMaxFileShares + 1) {
                break;
            }
        }
        if (share_name_taken(shares, name)) {
            continue;
        }
        seen_paths.push_back(normalized);
        shares.push_back(FileShareRoot{name, wide_to_utf8(normalized)});
    }
    return shares;
}

void list_file_share_roots(const std::vector<FileShareRoot>& shares, FileListResult& result,
                           const std::string& cursor) {
    result.entries.clear();
    result.truncated = false;
    result.next_cursor.clear();
    result.code = FileCode::Ok;
    result.reason.clear();
    if (!cursor.empty()) {
        result.code = FileCode::Refused;
        result.reason = "the share list has no pages";
        return;
    }
    result.entries.reserve(shares.size());
    for (const FileShareRoot& share : shares) {
        FileListEntry entry;
        entry.name = share.name;
        entry.directory = true;
        result.entries.push_back(std::move(entry));
    }
    std::sort(result.entries.begin(), result.entries.end(), file_list_entry_less);
}

FileCode split_file_share_path(const std::vector<FileShareRoot>& shares,
                               const std::string& fallback_root, const std::string& path,
                               std::string& root, std::string& relative,
                               std::string& error) {
    root.clear();
    relative.clear();
    error.clear();
    if (shares.empty()) {
        root = fallback_root;
        relative = path;
        return FileCode::Ok;
    }
    if (path.empty() || path.size() > kMaxFileBrowserPathBytes ||
        path.find('\\') != std::string::npos ||
        path.find(':') != std::string::npos ||
        path.find('\0') != std::string::npos || path.front() == '/') {
        error = "the path is not a plain relative path";
        return FileCode::Refused;
    }
    const size_t slash = path.find('/');
    const std::string name = path.substr(0, slash);
    if (!valid_operation_name(name)) {
        error = "a path component is not usable";
        return FileCode::Refused;
    }
    const std::wstring wide_name = utf8_to_wide(name);
    for (const FileShareRoot& share : shares) {
        if (_wcsicmp(utf8_to_wide(share.name).c_str(), wide_name.c_str()) != 0) {
            continue;
        }
        root = share.path;
        relative = slash == std::string::npos ? std::string() : path.substr(slash + 1);
        if (relative == "." || relative == "..") {
            root.clear();
            error = "a path component is not usable";
            return FileCode::Refused;
        }
        return FileCode::Ok;
    }
    error = "no shared folder has that name";
    return FileCode::NotFound;
}

FileReceiver::FileReceiver(bool observed, bool resumed) : impl_(std::make_shared<Impl>(observed, resumed)) {}
FileReceiver::~FileReceiver() {
    if (!impl_) return;
    if (!impl_->observed_mode) { (void)impl_->cleanup(impl_->keep_on_destroy, nullptr, true); return; }
    impl_->close_receive_admission();
    bool closed; { std::lock_guard lock(impl_->result->mutex); closed = impl_->result->status.hash_closed; }
    if (!closed) { try { std::thread([impl = impl_] { try { impl->cleanup(false); } catch (...) {} }).detach(); } catch (...) {} }
}

std::unique_ptr<FileReceiver> FileReceiver::create_observed(const FileReceiveOptions& options, FileReceiveObserver observer,
    std::function<std::shared_ptr<IObservedFileObject>(std::string*)> factory, std::string* error, FileCleanupObservation* cleanup) {
    if (error) error->clear();
    auto receiver = std::unique_ptr<FileReceiver>(new FileReceiver(true)); auto& impl = *receiver->impl_;
    impl.receive_observer = std::move(observer); impl.size = options.size; impl.digest = options.sha256; impl.cancelled = options.cancelled;
    impl.name = sanitize_received_name(options.name); impl.final_name = utf8_to_wide(impl.name);
    impl.result->status.observed = true; impl.result->status.resource = "file_receive_staging";
    impl.result->status.transfer_id = options.transfer_id; impl.result->status.name = impl.name;
    if (cleanup) *cleanup = receiver->observe_cleanup();
    std::lock_guard operation(impl.operation); Impl::Call call(impl);
    const auto& binding = impl.receive_observer.binding;
    if (!factory || !impl.receive_observer.retain_original || !impl.receive_observer.accept_file || !impl.receive_observer.confirm_digest || !impl.receive_observer.file_verified || !impl.receive_observer.file_opened ||
        binding.offer.transfer_id != options.transfer_id || binding.offer.size != options.size || binding.offer.digest != options.sha256 || binding.offer.final_leaf != impl.final_name ||
        binding.object.empty() || binding.file_object.empty() || (binding.sidecar_required && !impl.receive_observer.ensure_sidecar) || options.allow_resume || options.overwrite) {
        if (error) *error = "observed receiver requires its exact original staging offer without path adoption or replacement"; return {};
    }
    bool retained = false; try { retained = impl.receive_observer.retain_original(receiver->observe_receive_calls()); } catch (...) {}
    if (!retained) { if (error) *error = "original receiver retention was not acknowledged"; return {}; }
    if (!impl.hash_ready() || impl.is_cancelled()) { if (error) *error = "original receiver hash is unavailable or admission was cancelled"; return {}; }
    std::shared_ptr<IObservedFileObject> original;
    try { original = factory(error); } catch (...) { if (error) *error = "original staging factory did not return; keep its native obligation"; return {}; }
    bool accepted = false; try { accepted = impl.receive_observer.accept_file(original, error); } catch (...) {}
    if (!accepted || !original) { if (error && error->empty()) *error = "staging factory has no accepted original file"; return {}; }
    { std::lock_guard lock(impl.result->mutex); impl.original_file = original; }
    const auto status = original->status();
    if (!original->ready() || !status.observed || status.object_id != binding.file_object || status.mode != FileObjectMode::Staging || !status.position_known || status.position || status.published) {
        if (error && error->empty()) *error = "staging factory did not return the original unopened receive position"; return {};
    }
    impl.directory = std::filesystem::path(original->path()).parent_path().wstring();
    impl.final_path = (std::filesystem::path(impl.directory) / impl.final_name).wstring();
    std::string relative;
    if (!sanitize_received_directory(options.relative_path, relative)) { if (error) *error = "original receive directory component is invalid"; return {}; }
    const auto expected = absolute_path(join(absolute_path(utf8_to_wide(options.directory)), utf8_to_wide(relative)));
    if (expected.empty() || _wcsicmp(expected.c_str(), impl.directory.c_str()) != 0) { if (error) *error = "receive options do not name the original borrowed directory"; return {}; }
    uint64_t available = 0;
    if (!free_space(impl.directory, available) || options.size > available || available - options.size < kMinReceiveFreeSpace || impl.is_cancelled()) {
        if (error) *error = "original staging receive has insufficient space or closed admission"; return {};
    }
    if (binding.sidecar_required && !impl.receive_observer.ensure_sidecar(original, error)) {
        if (error && error->empty()) *error = "original sidecar confirmation was not acknowledged"; return {};
    }
    return receiver;
}
std::unique_ptr<FileReceiver> FileReceiver::create_resumed(const FileReceiveOptions& options, const std::shared_ptr<IResumedFileReceive>& owner,
    uint64_t* resume_offset, std::string* error, FileCleanupObservation* cleanup) {
    if (resume_offset) *resume_offset = 0; if (error) error->clear(); if (cleanup) *cleanup = {};
    std::string relative;
    if (!owner || !options.allow_resume || options.overwrite || !sanitize_received_directory(options.relative_path, relative) || relative != options.relative_path ||
        options.transfer_id != owner->offer().transfer_id || options.size != owner->offer().size || options.sha256 != owner->offer().digest) {
        if (error) *error = "resumed receiver needs the exact sealed offer without replacement"; return {};
    }
    FileReceiveOfferBinding offer = owner->offer(); offer.final_leaf = utf8_to_wide(sanitize_received_name(options.name));
    const auto parent = std::filesystem::path(utf8_to_wide(options.directory)) / utf8_to_wide(relative);
    if (read_cancelled(options.cancelled, error) || !owner->bind_receiver(offer, parent, options.cancelled, error)) return {};
    auto receiver = std::unique_ptr<FileReceiver>(new FileReceiver(false, true)); auto& impl = *receiver->impl_;
    impl.resumed_owner = owner; impl.size = options.size; impl.digest = options.sha256; impl.name = sanitize_received_name(options.name); impl.cancelled = options.cancelled;
    impl.final_name = offer.final_leaf; impl.final_path = (parent / offer.final_leaf).wstring();
    impl.result->status.observed = true; impl.result->status.resource = "file_receive_resume"; impl.result->status.name = impl.name;
    impl.result->status.transfer_id = options.transfer_id; impl.result->status.calls_drained = true;
    if (cleanup) *cleanup = receiver->observe_cleanup();
    {
        Impl::Call call(impl);
        if (!owner->start(error) || impl.is_cancelled()) {
            const auto reason = error && !error->empty() ? *error : std::string("resumed receive was cancelled during original file verification");
            (void)impl.cleanup_locked(true); if (error) *error = reason; return {};
        }
        const auto confirmed_offset = owner->offset(); uint64_t available = 0;
        if (confirmed_offset > impl.size || !free_space(parent.wstring(), available) || impl.size - confirmed_offset > available ||
            available - (impl.size - confirmed_offset) < kMinReceiveFreeSpace || impl.is_cancelled()) {
            (void)impl.cleanup_locked(true);
            if (error) *error = "resumed receive has insufficient remaining space or closed admission";
            return {};
        }
        impl.received = confirmed_offset;
    }
    if (resume_offset) *resume_offset = impl.received;
    return receiver;
}

std::unique_ptr<FileReceiver> FileReceiver::create(const FileReceiveOptions& options,
                                                   uint64_t* resume_offset,
                                                   std::string* error, FileCleanupObservation* cleanup) {
    if (resume_offset) {
        *resume_offset = 0;
    }
    std::unique_ptr<FileReceiver> receiver(new FileReceiver());
    Impl& impl = *receiver->impl_;
    impl.result->status.observed = true;
    impl.result->status.resource = "file_receive";
    impl.result->status.transfer_id = options.transfer_id;
    impl.cancelled = options.cancelled;
    if (cleanup) *cleanup = receiver->observe_cleanup();
    std::lock_guard operation(impl.operation);
    Impl::Call call(impl);
    impl.size = options.size;
    impl.digest = options.sha256;
    if (!impl.hash_ready()) {
        if (error) {
            *error = "SHA-256 is unavailable";
        }
        return nullptr;
    }
    if (impl.is_cancelled()) { if (error) *error = "file receive was cancelled"; return nullptr; }
    if (!secure_random(impl.generation.data(), impl.generation.size())) {
        if (error) *error = "cannot create the file cleanup claim";
        return nullptr;
    }

    const std::wstring directory = absolute_path(utf8_to_wide(options.directory));
    if (directory.empty()) {
        if (error) {
            *error = "the receive directory is not usable";
        }
        return nullptr;
    }
    if (!ensure_directory(directory, error)) {
        return nullptr;
    }
    std::wstring partial_directory;
    if (!ensure_partial_directory(directory, partial_directory, error)) {
        return nullptr;
    }
    std::string relative;
    if (!sanitize_received_directory(options.relative_path, relative)) {
        if (error) {
            *error = "the offered folder path is not usable";
        }
        return nullptr;
    }
    std::wstring final_directory;
    if (!ensure_subdirectory_chain(directory, utf8_to_wide(relative), final_directory,
                                   error)) {
        return nullptr;
    }
    impl.directory = final_directory;

    const std::wstring sanitized = sanitize_wide(utf8_to_wide(options.name));
    impl.name = wide_to_utf8(sanitized);
    { std::lock_guard lock(impl.result->mutex); impl.result->status.name = impl.name; }
    impl.final_name = sanitized;
    impl.overwrite = options.overwrite;
    impl.final_path = join(final_directory, impl.final_name);
    // A conflict is resolved by the caller before create(); by now the path
    // either does not exist or the caller asked to replace it.
    const DWORD target_attributes = GetFileAttributesW(long_path(impl.final_path).c_str());
    if (target_attributes != INVALID_FILE_ATTRIBUTES) {
        if ((target_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if (error) {
                *error = "the destination is an existing directory";
            }
            return nullptr;
        }
        if (!options.overwrite) {
            if (error) {
                *error = "the destination already exists";
            }
            return nullptr;
        }
    } else if (GetLastError() != ERROR_FILE_NOT_FOUND &&
               GetLastError() != ERROR_PATH_NOT_FOUND) {
        if (error) {
            *error = "cannot read the destination (error " +
                     std::to_string(GetLastError()) + ")";
        }
        return nullptr;
    }
    const std::wstring part_name = partial_file_name(impl.final_name);
    if (part_name.empty()) {
        if (error) {
            *error = "cannot name the partial file";
        }
        return nullptr;
    }
    impl.part_path = join(partial_directory, part_name);
    impl.sidecar_path = impl.part_path + L".chast";

    uint64_t resume = 0;
    bool resume_ok = false;
    if (options.allow_resume && path_exists(impl.part_path)) {
        Sidecar sidecar;
        FileIdentity metadata_identity;
        if (read_sidecar(impl.sidecar_path, sidecar, &metadata_identity) && sidecar.size == options.size &&
            sidecar.digest == options.sha256) {
            HANDLE existing = CreateFileW(long_path(impl.part_path).c_str(),
                                          GENERIC_READ | GENERIC_WRITE,
                                          FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN |
                                              FILE_FLAG_OPEN_REPARSE_POINT,
                                          nullptr);
            if (existing != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER size{};
                if (plain_handle(existing, false) && GetFileSizeEx(existing, &size) &&
                    size.QuadPart >= 0 &&
                    static_cast<uint64_t>(size.QuadPart) <= options.size) {
                    impl.file = existing;
                    impl.part.owned = impl.sidecar.owned = true;
                    (void)file_identity(existing, impl.part.identity);
                    impl.sidecar.identity = metadata_identity;
                    impl.keep_on_destroy = true;
                    resume = static_cast<uint64_t>(size.QuadPart);
                    resume_ok = true;
                } else {
                    CloseHandle(existing);
                }
            }
        }
    }

    if (resume_ok) {
        if (!write_sidecar(impl.sidecar_path, options.size, options.sha256, impl.generation,
                &impl.sidecar.identity, &impl.sidecar.owned)) {
            if (error) *error = "cannot claim the resumed partial file";
            return nullptr;
        }
        impl.received = resume;
        if (resume > 0) {
            LARGE_INTEGER start{};
            if (!SetFilePointerEx(impl.file, start, nullptr, FILE_BEGIN)) {
                if (error) {
                    *error = "cannot seek in the partial file";
                }
                return nullptr;
            }
            std::vector<uint8_t> buffer(kIoChunk);
            uint64_t left = resume;
            while (left > 0) {
                if (impl.is_cancelled()) { if (error) *error = "file receive was cancelled"; return nullptr; }
                const DWORD want = static_cast<DWORD>(std::min<uint64_t>(left, kIoChunk));
                DWORD read = 0;
                if (!ReadFile(impl.file, buffer.data(), want, &read, nullptr) || read == 0 ||
                    !impl.hash_update(buffer.data(), read)) {
                    if (error) {
                        *error = "cannot hash the partial file";
                    }
                    return nullptr;
                }
                left -= read;
            }
        }
        LARGE_INTEGER end{};
        end.QuadPart = static_cast<LONGLONG>(resume);
        SetFilePointerEx(impl.file, end, nullptr, FILE_BEGIN);
    } else {
        impl.file = CreateFileW(long_path(impl.part_path).c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN |
                                    FILE_FLAG_OPEN_REPARSE_POINT,
                                nullptr);
        if (impl.file == INVALID_HANDLE_VALUE) {
            if (error) {
                *error = "cannot create the partial file (error " +
                         std::to_string(GetLastError()) + ")";
            }
            return nullptr;
        }
        if (!plain_handle(impl.file, false)) {
            CloseHandle(impl.file);
            impl.file = INVALID_HANDLE_VALUE;
            if (error) {
                *error = "the partial file is a reparse point";
            }
            return nullptr;
        }
        impl.part.owned = true;
        (void)file_identity(impl.file, impl.part.identity);
        impl.received = 0;
        const bool sidecar_written = write_sidecar(impl.sidecar_path, options.size, options.sha256, impl.generation,
            &impl.sidecar.identity, &impl.sidecar.owned);
        if (!sidecar_written) {
            if (error) {
                *error = "cannot write the resume sidecar";
            }
            return nullptr;
        }
    }

    uint64_t available = 0;
    if (!free_space(directory, available) ||
        available < (options.size - impl.received) + kMinReceiveFreeSpace) {
        if (error) {
            *error = "not enough free space in the receive directory";
        }
        return nullptr;
    }

    if (impl.is_cancelled()) { if (error) *error = "file receive was cancelled"; return nullptr; }
    if (resume_offset) {
        *resume_offset = impl.received;
    }
    impl.keep_on_destroy = true;
    return receiver;
}

bool FileReceiver::write(const uint8_t* data, size_t size, std::string* error) {
    Impl& impl = *impl_;
    std::lock_guard operation(impl.operation);
    if (impl.resumed_mode) {
        if (impl.cleanup_requested || impl.is_cancelled() || impl.received > impl.size || size > impl.size - impl.received || (!data && size)) {
            if (error) *error = "resumed receiver is closed or its chunk is outside the original offer"; return false;
        }
        Impl::Call call(impl); size_t offset = 0;
        while (offset != size) {
            const auto count = std::min<size_t>(kIoChunk, size - offset);
            if (impl.is_cancelled() || !impl.resumed_owner->write(impl.received, {data + offset, count}, error)) {
                impl.close_receive_admission(); return false;
            }
            impl.received += count; offset += count;
        }
        return true;
    }
    if ((impl.observed_mode ? !impl.original_file : impl.file == INVALID_HANDLE_VALUE) || impl.cleanup_requested) {
        if (error) {
            *error = "the receiver is not open";
        }
        return false;
    }
    Impl::Call call(impl);
    if (size > impl.size - impl.received) {
        if (error) {
            *error = "the stream carries more bytes than the offer";
        }
        return false;
    }
    const uint8_t* cursor = data;
    size_t left = size;
    while (left > 0) {
        if (impl.is_cancelled()) { if (error) *error = "file receive was cancelled"; return false; }
        const DWORD want = static_cast<DWORD>(std::min<size_t>(left, kIoChunk));
        DWORD written = 0;
        size_t original_written = 0;
        const bool wrote = impl.observed_mode ? impl.original_file->write({cursor, want}, original_written, error) : WriteFile(impl.file, cursor, want, &written, nullptr) != FALSE;
        if (impl.observed_mode) written = static_cast<DWORD>(original_written);
        if (!wrote || !written || written > want) {
            if (impl.observed_mode) { if (error && error->empty()) *error = "original staging write was not acknowledged"; return false; }
            if (error) {
                *error = "cannot write the partial file (error " +
                         std::to_string(GetLastError()) + ")";
            }
            return false;
        }
        if (!impl.hash_update(cursor, written)) {
            if (error) {
                *error = "SHA-256 failed";
            }
            return false;
        }
        impl.received += written;
        cursor += written;
        left -= written;
    }
    return true;
}

bool FileReceiver::checkpoint(FileReceiveCheckpoint& out, std::string* error) {
    out = {}; if (error) error->clear(); auto& impl = *impl_; std::lock_guard operation(impl.operation);
    if (!impl.observed_mode || !impl.receive_observer.binding.sidecar_required || !impl.receive_observer.confirm_checkpoint ||
        !impl.receive_observer.checkpoint_confirmed || !impl.original_file || impl.cleanup_requested || impl.is_cancelled()) {
        if (error) *error = "checkpoint requires the original open receiver and its durable sidecar callbacks"; return false;
    }
    Impl::Call call(impl);
    const auto fail = [&](const char* message) {
        const auto reason = error && !error->empty() ? *error : std::string(message);
        (void)impl.cleanup_locked(false); if (error) *error = reason; return false;
    };
    std::optional<FileReceiveCheckpoint> previous;
    { std::lock_guard lock(impl.result->mutex); previous = impl.checkpoint_observation; }
    if (previous && previous->offset == impl.received) {
        bool confirmed = false; try { confirmed = impl.receive_observer.checkpoint_confirmed(*previous); } catch (...) {}
        if (!confirmed) return fail("the original checkpoint has no durable confirmation"); out = *previous; return true;
    }
    if (previous && previous->ordinal == kMaxReceiveCheckpoints) {
        if (error) *error = "original receiver checkpoint capacity exhausted"; return false;
    }
    FileReceiveCheckpoint checkpoint; checkpoint.binding = impl.receive_observer.binding;
    checkpoint.ordinal = previous ? previous->ordinal + 1 : 1; checkpoint.offset = impl.received;
    EVP_MD_CTX* copy = EVP_MD_CTX_new(); unsigned length = 0;
    const bool cloned = copy && impl.observed_hash && EVP_MD_CTX_copy_ex(copy, impl.observed_hash) == 1 &&
        EVP_DigestFinal_ex(copy, checkpoint.prefix_digest.data(), &length) == 1 && length == checkpoint.prefix_digest.size();
    EVP_MD_CTX_free(copy); if (!cloned) return fail("original prefix SHA-256 snapshot failed");
    { std::lock_guard lock(impl.result->mutex); impl.checkpoint_observation = checkpoint; }
    if (impl.is_cancelled() || !impl.original_file->flush(error)) return fail("original checkpoint Flush was not acknowledged");
    const auto native = impl.original_file->status(); checkpoint.flush_sequence = native.sequence;
    { std::lock_guard lock(impl.result->mutex); impl.checkpoint_observation = checkpoint; }
    bool confirmed = false;
    try { confirmed = impl.receive_observer.confirm_checkpoint(checkpoint, error) && impl.receive_observer.checkpoint_confirmed(checkpoint); } catch (...) {}
    if (!confirmed || impl.is_cancelled()) return fail("original checkpoint prefix/native confirmation was not acknowledged");
    out = checkpoint; return true;
}
bool FileReceiver::checkpoint(FileReceiveResumeCheckpoint& out, std::string* error) {
    if (error) error->clear(); auto& impl = *impl_; std::lock_guard operation(impl.operation);
    if (!impl.resumed_mode || impl.cleanup_requested || impl.is_cancelled()) { if (error) *error = "checkpoint requires its actual open resumed receiver"; return false; }
    Impl::Call call(impl); FileReceiveResumeCheckpoint checkpoint;
    if (!impl.resumed_owner->checkpoint(checkpoint, error) || impl.is_cancelled()) { impl.close_receive_admission(); return false; }
    out = std::move(checkpoint); return true;
}

bool FileReceiver::finish(std::string& final_path, std::string* error) {
    Impl& impl = *impl_;
    std::lock_guard operation(impl.operation);
    final_path.clear();
    if (impl.resumed_mode) {
        if (impl.cleanup_requested || impl.is_cancelled() || impl.received != impl.size) { if (error) *error = "resumed receive is closed or incomplete"; return false; }
        Impl::Call call(impl);
        if (!impl.resumed_owner->finish(error) || impl.is_cancelled() || !impl.resumed_owner->publish(final_path, error) || impl.is_cancelled()) {
            const auto reason = error && !error->empty() ? *error : std::string("resumed publication was cancelled or unconfirmed");
            final_path.clear(); (void)impl.cleanup_locked(true); if (error) *error = reason; return false;
        }
        impl.published = true; (void)impl.cleanup_locked(false); return true;
    }
    if ((impl.observed_mode ? !impl.original_file : impl.file == INVALID_HANDLE_VALUE) || impl.cleanup_requested) {
        if (error) {
            *error = "the receiver is not open";
        }
        return false;
    }
    Impl::Call call(impl);
    if (impl.is_cancelled()) {
        (void)impl.cleanup_locked(true);
        if (error) *error = "file receive was cancelled";
        return false;
    }
    if (impl.received != impl.size) {
        (void)impl.cleanup_locked(true);
        if (error) {
            *error = "the stream ended at " + std::to_string(impl.received) + " of " +
                     std::to_string(impl.size) + " bytes";
        }
        return false;
    }
    std::array<uint8_t, 32> digest{};
    if (!impl.hash_finish(digest)) {
        impl.discard_required = true;
        (void)impl.cleanup_locked(false);
        if (error) {
            *error = "SHA-256 failed";
        }
        return false;
    }
    if (impl.observed_mode && !impl.receive_observer.confirm_digest(impl.received, digest, error)) {
        const auto original_error = error ? *error : std::string{}; impl.discard_required = true; (void)impl.cleanup_locked(false);
        if (error) *error = original_error.empty() ? "original receive digest was not acknowledged" : original_error; return false;
    }
    if (digest != impl.digest) {
        impl.discard_required = true;
        (void)impl.cleanup_locked(false);
        if (error) {
            *error = "the received bytes do not match the offered SHA-256";
        }
        return false;
    }
    if (impl.observed_mode) {
        if (impl.is_cancelled() || !impl.original_file->flush(error) || !impl.original_file->publish(impl.final_name, false, error)) {
            const auto original_error = error ? *error : std::string{}; (void)impl.cleanup_locked(false);
            if (error) *error = original_error.empty() ? "original staging publication was not acknowledged" : original_error; return false;
        }
        impl.published = true; (void)impl.cleanup_locked(false); final_path = wide_to_utf8(impl.final_path); return true;
    }
    if (!FlushFileBuffers(impl.file)) {
        (void)impl.cleanup_locked(true);
        if (error) {
            *error = "cannot flush the received file";
        }
        return false;
    }
    if (!CloseHandle(impl.file)) {
        (void)impl.cleanup_locked(true);
        if (error) *error = "cannot close the received file";
        return false;
    }
    impl.file = INVALID_HANDLE_VALUE;
    if (impl.is_cancelled()) {
        (void)impl.cleanup_locked(true);
        if (error) *error = "file receive was cancelled";
        return false;
    }
    DWORD move_flags = MOVEFILE_WRITE_THROUGH;
    if (impl.overwrite) {
        move_flags |= MOVEFILE_REPLACE_EXISTING;
    }
    if (!MoveFileExW(long_path(impl.part_path).c_str(), long_path(impl.final_path).c_str(),
                     move_flags)) {
        const auto code = GetLastError();
        (void)impl.cleanup_locked(true);
        if (error) {
            *error = "cannot move the received file into place (error " +
                     std::to_string(code) + ")";
        }
        return false;
    }
    impl.published = true;
    impl.part.removed = true; // The owned part was committed to its final name.
    (void)impl.cleanup_locked(false);
    final_path = wide_to_utf8(impl.final_path);
    return true;
}

bool FileReceiver::abort(bool keep_partial, std::string* error) {
    return impl_->cleanup(keep_partial, error);
}

FileCleanupObservation FileReceiver::observe_cleanup() const {
    if (impl_->resumed_mode) return FileCleanupObservation([impl = impl_] { return impl->resumed_status(); }, [impl = impl_] { return impl->cleanup(true); });
    if (impl_->observed_mode) return FileCleanupObservation([impl = impl_] { return impl->observed_status(); }, [impl = impl_] { return impl->cleanup(false); });
    return FileCleanupObservation(impl_->result, [impl = impl_] {
        return impl->cleanup(false); // An existing disposition is read under operation.
    });
}
FileReceiveCallObservation FileReceiver::observe_receive_calls() const {
    if (!impl_->observed_mode) return {};
    return {[impl = impl_] {
        std::lock_guard lock(impl->result->mutex); FileReceiveCallStatus status; status.binding = impl->receive_observer.binding;
        status.observed = impl->result->status.observed; status.ordinary_closed = impl->receive_closed;
        status.calls_drained = impl->result->status.calls_drained; status.hash_released = impl->result->status.hash_closed;
        status.checkpoint = impl->checkpoint_observation; return status;
    }, [impl = impl_] { impl->close_receive_admission(); }, [impl = impl_] { return impl->cleanup(false); }};
}

FileCleanupObservation FileReceiver::discard_preserved() {
    std::lock_guard operation(impl_->operation);
    FileCleanupStatus status;
    { std::lock_guard lock(impl_->result->mutex); status = impl_->result->status; }
    if (!impl_->cleanup_requested || impl_->published || !impl_->preserve) return observe_cleanup();
    if (!status.complete()) {
        // Tighten a still-pending disposition before any completion proof.
        impl_->preserve = false;
        Impl::Call call(*impl_);
        (void)impl_->cleanup_locked(false);
        return observe_cleanup();
    }
    auto removal = std::make_shared<Impl>(false);
    removal->part_path = impl_->part_path; removal->sidecar_path = impl_->sidecar_path;
    removal->part = impl_->part; removal->sidecar = impl_->sidecar;
    removal->size = impl_->size; removal->digest = impl_->digest; removal->generation = impl_->generation;
    removal->result->status.observed = true;
    removal->result->status.resource = "file_receive_discard";
    removal->result->status.name = impl_->name;
    removal->result->status.transfer_id = status.transfer_id;
    FileCleanupObservation result(removal->result, [removal] { return removal->cleanup(false); });
    (void)removal->cleanup(false);
    return result;
}

uint64_t FileReceiver::received() const {
    return impl_->received;
}

bool FileReceiver::resumed() const { return impl_->resumed_mode; }

uint64_t FileReceiver::size() const {
    return impl_->size;
}

const std::string& FileReceiver::name() const {
    return impl_->name;
}

}  // namespace chast
