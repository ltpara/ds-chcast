#define NOMINMAX
#include "chast/file_owner.h"
#include "chast/control_cleanup_journal.h"
#include <windows.h>
#include <winternl.h>
#include <openssl/sha.h>
#include <algorithm>
#include <atomic>
#include <mutex>

namespace chast {
namespace {
using OpenRelative = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
    PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
using StatusError = ULONG(NTAPI*)(NTSTATUS);
using SetRelative = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
// The public winternl.h subset omits FileRenameInformation (native value 10).
constexpr auto kRenameInformation = static_cast<FILE_INFORMATION_CLASS>(10);
struct RelativeRename { BOOLEAN replace; HANDLE parent; ULONG length; WCHAR name[1]; };
bool nt_ok(uint32_t v) { return static_cast<int32_t>(v) >= 0 && v != 0x103; }
uint64_t bits(HANDLE h) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h)); }
HANDLE handle(uint64_t h) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h)); }
std::wstring unprefix(std::wstring s) {
    if (s.starts_with(L"\\\\?\\UNC\\")) return L"\\\\" + s.substr(8);
    if (s.starts_with(L"\\\\?\\")) s.erase(0, 4); return s;
}
std::wstring system_path(const std::filesystem::path& p) {
    const auto s = p.wstring(); if (s.starts_with(L"\\\\?\\")) return s;
    return s.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + s.substr(2) : L"\\\\?\\" + s;
}
bool digest(std::span<const uint8_t> bytes, std::array<uint8_t, 32>& out) {
    // This linked one-shot hash owns no Windows provider or hash handles.
    return SHA256(bytes.data(), bytes.size(), out.data()) != nullptr;
}
void query(HANDLE h, FileObjectResult& r, unsigned at) {
    FILE_ID_INFO id{}; BY_HANDLE_FILE_INFORMATION info{}; LARGE_INTEGER size{};
    r.values[at] = GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof(id)); r.errors[at] = r.values[at] ? 0 : GetLastError();
    r.values[at + 1] = GetFileInformationByHandle(h, &info); r.errors[at + 1] = r.values[at + 1] ? 0 : GetLastError();
    r.values[at + 2] = GetFileSizeEx(h, &size); r.errors[at + 2] = r.values[at + 2] ? 0 : GetLastError();
    r.executed |= static_cast<uint8_t>(7u << at);
    if (r.values[at]) { r.identity.volume = id.VolumeSerialNumber; std::copy(std::begin(id.FileId.Identifier), std::end(id.FileId.Identifier), r.identity.file_id.begin()); }
    if (r.values[at + 1]) { r.identity.created = (static_cast<uint64_t>(info.ftCreationTime.dwHighDateTime) << 32) | info.ftCreationTime.dwLowDateTime;
        r.identity.attributes = info.dwFileAttributes; r.identity.links = info.nNumberOfLinks; }
    if (r.values[at + 2]) r.length = static_cast<uint64_t>(size.QuadPart);
}
bool plain(const FileObjectIdentity& i, FileObjectMode mode) {
    return i.created && std::any_of(i.file_id.begin(), i.file_id.end(), [](auto b) { return b; }) &&
        !(i.attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) && i.links &&
        // Reopened owners may observe a linked object for their own Close.
        // Resume's private prefix/write gates still require a single link.
        (mode == FileObjectMode::Source || mode == FileObjectMode::Resume || i.links == 1);
}
class ObservedFileObject final : public IObservedFileObject {
    FileObjectObserver observer_;
    FileObjectApiProvider api_;
    FileObjectPreparation preparation_;
    FileObjectMode mode_;
    std::wstring path_, system_path_, published_leaf_, publication_attempted_leaf_;
    std::wstring cleanup_system_path_;
    std::vector<uint64_t> anchors_;
    std::shared_ptr<IOriginalDirectoryBorrow> parent_borrow_;
    uint64_t file_ = 0, probe_ = 0, sequence_ = 0, position_ = 0, length_ = 0;
    FileObjectIdentity identity_;
    OpenRelative open_ = nullptr;
    SetRelative rename_ = nullptr;
    StatusError status_error_ = nullptr;
    FileObjectIntent pending_intent_;
    FileObjectResult pending_result_;
    mutable std::mutex mutex_;
    std::atomic<bool> closed_{false};
    bool prepared_ = false, pending_ = false, returned_ = false, submitted_ = false, fatal_ = false;
    bool open_known_ = true, opened_ = false, open_failed_ = false, identity_known_ = false, position_known_ = true;
    bool flushed_ = false, published_ = false, deleted_ = false, resolved_ = false, initialized_ = false;
    bool publication_uncertain_ = false, publication_observed_ = false;
    std::string error_;
    uint64_t parent_handle() const { return preparation_.borrowed_parent ? preparation_.borrowed_parent->root.handle : anchors_.back(); }
    FileObjectCleanupStatus status_locked() const {
        FileObjectCleanupStatus s; s.object_id = observer_.object_id; s.mode = mode_; s.sequence = sequence_; s.position = position_; s.length = length_;
        s.observed = true; s.ordinary_closed = closed_; s.effects_known = !pending_ && !fatal_; s.error = error_;
        s.open_known = open_known_; s.opened = opened_; s.identity_known = identity_known_; s.identity = identity_; s.position_known = position_known_;
        s.data_flushed = flushed_; s.published = published_; s.published_leaf = published_leaf_; s.delete_accepted = deleted_; s.file_closed = !file_;
        s.publication_uncertain = publication_uncertain_; s.publication_observed = publication_observed_; s.publication_attempted_leaf = publication_attempted_leaf_;
        s.probe_closed = !probe_; s.namespace_resolved = resolved_;
        s.anchors_closed = std::all_of(anchors_.begin(), anchors_.end(), [](auto h) { return !h; }); return s;
    }
    FileObjectResult native(const FileObjectIntent& i, std::span<uint8_t> bytes, std::span<const uint8_t> input) {
        if (api_) if (auto r = api_(i)) return *r;
        FileObjectResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.executed = 1;
        switch (i.api) {
        case FileObjectApi::Open: {
            UNICODE_STRING leaf{}; leaf.Buffer = preparation_.leaf.data(); leaf.Length = static_cast<USHORT>(preparation_.leaf.size() * sizeof(wchar_t)); leaf.MaximumLength = leaf.Length;
            OBJECT_ATTRIBUTES attributes{}; attributes.Length = sizeof(attributes); attributes.RootDirectory = handle(i.handle);
            attributes.ObjectName = &leaf; attributes.Attributes = OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE;
            IO_STATUS_BLOCK io{}; HANDLE opened = nullptr;
            const auto status = open_(&opened, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE |
                (writable_file_object(mode_) ? FILE_WRITE_DATA | DELETE : 0), &attributes, &io, nullptr,
                FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, temporary_file_object(mode_) ? FILE_CREATE : FILE_OPEN,
                FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
            r.values[0] = static_cast<uint32_t>(status); r.errors[0] = status < 0 ? status_error_(status) : 0;
            r.handle = bits(opened); r.information = io.Information; r.io_status = static_cast<uint32_t>(io.Status); break;
        }
        case FileObjectApi::QueryIdentity: query(handle(i.handle), r, 0); break;
        case FileObjectApi::Read: {
            DWORD count = 0; r.values[0] = ReadFile(handle(i.handle), bytes.data(), i.requested, &count, nullptr); r.errors[0] = r.values[0] ? 0 : GetLastError();
            r.transferred = count; r.executed = 3;
            if (count <= bytes.size()) r.values[1] = digest(bytes.first(count), r.digest);
            break;
        }
        case FileObjectApi::Write: {
            DWORD count = 0; r.values[0] = WriteFile(handle(i.handle), input.data(), i.requested, &count, nullptr);
            r.errors[0] = r.values[0] ? 0 : GetLastError(); r.transferred = count; break;
        }
        case FileObjectApi::Seek: {
            LARGE_INTEGER wanted{}, actual{}; wanted.QuadPart = static_cast<LONGLONG>(i.offset);
            r.values[0] = SetFilePointerEx(handle(i.handle), wanted, &actual, FILE_BEGIN); r.errors[0] = r.values[0] ? 0 : GetLastError();
            if (r.values[0]) r.position = static_cast<uint64_t>(actual.QuadPart); break;
        }
        case FileObjectApi::Flush: r.values[0] = FlushFileBuffers(handle(i.handle)); r.errors[0] = r.values[0] ? 0 : GetLastError(); break;
        case FileObjectApi::Truncate: {
            FILE_END_OF_FILE_INFO end{}; end.EndOfFile.QuadPart = static_cast<LONGLONG>(i.offset);
            r.values[0] = SetFileInformationByHandle(handle(i.handle), FileEndOfFileInfo, &end, sizeof(end));
            r.errors[0] = r.values[0] ? 0 : GetLastError();
            LARGE_INTEGER length{}; r.values[1] = GetFileSizeEx(handle(i.handle), &length);
            r.errors[1] = r.values[1] ? 0 : GetLastError(); r.executed = 3;
            if (r.values[1]) r.length = static_cast<uint64_t>(length.QuadPart); break;
        }
        case FileObjectApi::Publish: {
            alignas(RelativeRename) std::array<uint8_t, sizeof(RelativeRename) + 256 * sizeof(wchar_t)> storage{};
            auto* rename = reinterpret_cast<RelativeRename*>(storage.data()); rename->replace = i.replace;
            rename->parent = handle(parent_handle()); rename->length = static_cast<ULONG>(i.leaf.size() * sizeof(wchar_t));
            std::copy(i.leaf.begin(), i.leaf.end(), rename->name); IO_STATUS_BLOCK io{};
            const auto status = rename_(handle(i.handle), &io, rename, static_cast<ULONG>(sizeof(RelativeRename) + rename->length), kRenameInformation);
            r.values[0] = static_cast<uint32_t>(status); r.errors[0] = status < 0 ? status_error_(status) : 0;
            r.information = io.Information; r.io_status = static_cast<uint32_t>(io.Status); break;
        }
        case FileObjectApi::QueryName: {
            std::array<wchar_t, kFileObjectNameCapacity> name{};
            r.values[0] = GetFinalPathNameByHandleW(handle(i.handle), name.data(), i.requested, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            r.errors[0] = r.values[0] ? 0 : GetLastError();
            if (r.values[0] && r.values[0] < name.size()) r.name.assign(name.data(), r.values[0]); break;
        }
        case FileObjectApi::Delete: {
            FILE_DISPOSITION_INFO disposition{TRUE}; r.values[0] = SetFileInformationByHandle(handle(i.handle), FileDispositionInfo, &disposition, sizeof(disposition));
            r.errors[0] = r.values[0] ? 0 : GetLastError(); break;
        }
        case FileObjectApi::Close: case FileObjectApi::CloseProbe: case FileObjectApi::CloseAnchor:
            r.values[0] = CloseHandle(handle(i.handle)); r.errors[0] = r.values[0] ? 0 : GetLastError(); break;
        case FileObjectApi::Probe: {
            HANDLE current = CreateFileW(cleanup_system_path_.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            r.values[0] = current != INVALID_HANDLE_VALUE; r.errors[0] = r.values[0] ? 0 : GetLastError(); r.handle = r.values[0] ? bits(current) : 0;
            if (r.values[0]) { query(current, r, 1); r.values[4] = CloseHandle(current); r.errors[4] = r.values[4] ? 0 : GetLastError(); r.executed |= 16; } break;
        }
        }
        return r;
    }
    void outcome(const FileObjectIntent& i, const FileObjectResult& r) {
        error_.clear(); const auto failed = [&](uint32_t e) { error_ = "original file API remains unresolved (Windows error " + std::to_string(e) + ")"; };
        switch (i.api) {
        case FileObjectApi::Open:
            if (static_cast<int32_t>(r.values[0]) < 0 && !r.handle) { open_failed_ = true; open_known_ = !temporary_file_object(mode_) || r.values[0] == 0xc0000035u; failed(r.errors[0]); }
            else if (static_cast<int32_t>(r.values[0]) >= 0 && static_cast<int32_t>(r.io_status) >= 0 &&
                r.information == (temporary_file_object(mode_) ? FILE_CREATED : FILE_OPENED) && r.handle && r.handle != UINT64_MAX &&
                (!preparation_.borrowed_parent || r.handle != preparation_.borrowed_parent->root.handle) &&
                std::none_of(anchors_.begin(), anchors_.end(), [&](auto h) { return h == r.handle; })) {
                file_ = r.handle; opened_ = open_known_ = true;
            } else { fatal_ = true; error_ = "original file open did not return its unambiguous handle/disposition"; } break;
        case FileObjectApi::QueryIdentity:
            if (r.values[0] && r.values[1] && r.values[2] && r.length <= INT64_MAX && plain(r.identity, mode_)) {
                length_ = r.length;
                if (identity_known_ && !identity_.same_object(r.identity)) { fatal_ = true; error_ = "original file handle identity changed"; }
                else { identity_ = r.identity; identity_known_ = true; }
            } else if (!r.values[0] || !r.values[1] || !r.values[2]) failed(!r.values[0] ? r.errors[0] : !r.values[1] ? r.errors[1] : r.errors[2]);
            else error_ = "original file is not a verified plain object"; break;
        case FileObjectApi::Read: case FileObjectApi::Write:
            if (i.api == FileObjectApi::Write) flushed_ = false;
            if (r.transferred > i.requested || position_ > static_cast<uint64_t>(INT64_MAX) - r.transferred) { fatal_ = true; error_ = "original file return exceeds its requested range"; break; }
            if (r.values[0]) position_ += r.transferred; else { position_known_ = false; closed_ = true; failed(r.errors[0]); }
            if (i.api == FileObjectApi::Read && !r.values[1]) { closed_ = true; error_ = "original read bytes have no computed digest"; } break;
        case FileObjectApi::Seek:
            if (r.values[0]) { position_ = r.position; position_known_ = true; if (r.position != i.offset) { fatal_ = true; error_ = "original file seek returned another position"; } }
            else { position_known_ = false; closed_ = true; failed(r.errors[0]); } break;
        case FileObjectApi::Flush: flushed_ = r.values[0] != 0; if (!r.values[0]) failed(r.errors[0]); break;
        case FileObjectApi::Truncate:
            if (r.values[0]) flushed_ = false;
            if (r.values[1]) length_ = r.length;
            if (!r.values[0] || !r.values[1] || r.length != i.offset) { closed_ = true; error_ = "original truncate did not confirm the exact checkpoint length"; }
            break;
        case FileObjectApi::Publish:
            publication_attempted_leaf_ = i.leaf;
            if (r.values[0] == 0x103) { fatal_ = true; error_ = "synchronous original publication returned STATUS_PENDING"; }
            else if (nt_ok(r.values[0]) && nt_ok(r.io_status)) { published_ = true; published_leaf_ = i.leaf; closed_ = true;
                if (mode_ == FileObjectMode::Staging) cleanup_system_path_ = system_path(std::filesystem::path(preparation_.parent) / published_leaf_); }
            else { publication_uncertain_ = true; failed(r.errors[0]); } break;
        case FileObjectApi::QueryName:
            if (r.values[0] && r.values[0] < kFileObjectNameCapacity) {
                const auto where = file_object_name_disposition(preparation_, publication_attempted_leaf_, r.name);
                if (where == FileObjectNameDisposition::Temporary) publication_uncertain_ = false;
                else if (where == FileObjectNameDisposition::Published) {
                    publication_uncertain_ = false; publication_observed_ = published_ = true; published_leaf_ = publication_attempted_leaf_; closed_ = true;
                    if (mode_ == FileObjectMode::Staging) cleanup_system_path_ = system_path(std::filesystem::path(preparation_.parent) / published_leaf_);
                }
            }
            if (publication_uncertain_) error_ = "original failed publication name remains unresolved (Windows error " + std::to_string(r.errors[0]) + ")";
            break;
        case FileObjectApi::Delete: if (r.values[0]) deleted_ = true; else failed(r.errors[0]); break;
        case FileObjectApi::Close: if (r.values[0]) file_ = 0; else failed(r.errors[0]); break;
        case FileObjectApi::CloseProbe: if (r.values[0]) probe_ = 0; else failed(r.errors[0]); break;
        case FileObjectApi::CloseAnchor: if (r.values[0]) anchors_[i.anchor] = 0; else failed(r.errors[0]); break;
        case FileObjectApi::Probe:
            if (!r.values[0]) { resolved_ = r.errors[0] == ERROR_FILE_NOT_FOUND || r.errors[0] == ERROR_PATH_NOT_FOUND;
                if (!opened_ && open_failed_ && resolved_) open_known_ = true; if (!resolved_) failed(r.errors[0]); }
            else { probe_ = r.values[4] ? 0 : r.handle; resolved_ = opened_ && r.values[1] && r.values[2] && !identity_.same_object(r.identity);
                if (!r.values[4]) failed(r.errors[4]); else if (!resolved_) error_ = "original temporary path remains present or cannot be assigned to a different object"; } break;
        }
    }
    bool perform(FileObjectIntent i, std::span<uint8_t> bytes = {}, std::span<const uint8_t> input = {}) {
        if (pending_ || fatal_ || sequence_ == UINT64_MAX || (!i.cleanup && closed_)) return false;
        i.object_id = observer_.object_id; i.sequence = sequence_ + 1;
        i.handle = i.api == FileObjectApi::Open ? parent_handle() : i.api == FileObjectApi::Probe ? 0 :
            i.api == FileObjectApi::CloseAnchor ? anchors_[i.anchor] : i.api == FileObjectApi::CloseProbe ? probe_ : file_;
        pending_intent_ = i; sequence_ = i.sequence; pending_ = true; returned_ = submitted_ = false;
        bool authorized = false; try { authorized = observer_.prepare(i); } catch (...) {}
        bool ordinary = true;
        if (!i.cleanup && observer_.ordinary_admitted) { try { ordinary = observer_.ordinary_admitted(); } catch (...) { ordinary = false; } }
        if (!authorized || !ordinary || (!i.cleanup && closed_) || (i.api == FileObjectApi::Open && observer_.source_access && !observer_.source_access->ready())) {
            try { observer_.not_submitted(i); } catch (...) {} error_ = "original file API was not submitted; retire its exact intent"; return false;
        }
        if (i.api == FileObjectApi::Open) open_known_ = false;
        submitted_ = true;
        try { pending_result_ = native(i, bytes, input); } catch (...) { error_ = "original file API did not return its result"; return false; }
        returned_ = true;
        if (pending_result_.sequence != i.sequence || pending_result_.api != i.api) { fatal_ = true; error_ = "file provider returned another operation"; return false; }
        if (i.api == FileObjectApi::Read && pending_result_.values[1]) {
            std::array<uint8_t, 32> actual{};
            if (pending_result_.transferred > bytes.size() || !digest(bytes.first(pending_result_.transferred), actual) || actual != pending_result_.digest) {
                fatal_ = true; error_ = "file read result does not describe its original returned bytes"; return false;
            }
        }
        outcome(i, pending_result_);
        bool saved = false; try { saved = observer_.complete(pending_result_); } catch (...) {}
        if (!saved) { closed_ = true; error_ = "original file result has not been persisted"; return false; }
        pending_ = false; return !fatal_;
    }
    bool call(FileObjectApi api, bool cleanup) { FileObjectIntent i; i.api = api; i.cleanup = cleanup; return perform(std::move(i)); }
    bool recover() {
        if (fatal_) return false;
        if (pending_) { try { if (returned_) observer_.complete(pending_result_); else if (!submitted_) observer_.not_submitted(pending_intent_); } catch (...) {} }
        FileObjectRecovery r = FileObjectRecovery::Blocked; try { r = observer_.recover_cleanup(sequence_); } catch (...) {}
        if (r == FileObjectRecovery::Blocked) { error_ = "original file journal cannot reconcile its exact outcome"; return false; }
        if (r == FileObjectRecovery::NoPreparation && (sequence_ || opened_)) { fatal_ = true; error_ = "opened file lost its preparation"; return false; }
        prepared_ = r == FileObjectRecovery::Retiring; pending_ = false; error_.clear(); return true;
    }
    bool io_ready(std::string* error) const {
        const bool ready = initialized_ && !closed_ && !pending_ && !fatal_ && !publication_uncertain_ && file_ && identity_known_ && position_known_;
        if (error) *error = ready ? std::string{} : "original file ordinary admission is closed or its outcome is unresolved"; return ready;
    }
public:
    ObservedFileObject(FileObjectMode mode, FileObjectObserver o, FileObjectApiProvider api) : observer_(std::move(o)), api_(std::move(api)), mode_(mode) {}
    // Raw handles are released only by explicit original closure operations.
    const std::wstring& path() const override { return path_; }
    bool ready() const override { std::unique_lock lock(mutex_, std::try_to_lock); return lock.owns_lock() && io_ready(nullptr); }
    void close_admission() override { closed_ = true; }
    FileObjectCleanupStatus status() const override {
        std::unique_lock lock(mutex_, std::try_to_lock); if (lock.owns_lock()) return status_locked();
        FileObjectCleanupStatus s; s.object_id = observer_.object_id; s.mode = mode_; s.observed = true; s.ordinary_closed = closed_; s.calling = true; return s;
    }
    bool read(std::span<uint8_t> bytes, size_t& received, std::string* error) override {
        received = 0; std::lock_guard lock(mutex_); if (!io_ready(error)) return false;
        if (bytes.empty() || bytes.size() > kFileObjectChunk || position_ > INT64_MAX - bytes.size()) { if (error) *error = "file read chunk is outside the bounded API range"; return false; }
        std::vector<uint8_t> original(bytes.size()); FileObjectIntent i; i.api = FileObjectApi::Read; i.offset = position_; i.requested = static_cast<uint32_t>(bytes.size());
        if (!perform(std::move(i), original) || !pending_result_.values[0] || !pending_result_.values[1]) { if (error) *error = error_; return false; }
        received = pending_result_.transferred; std::copy_n(original.begin(), received, bytes.begin()); if (error) error->clear(); return true;
    }
    bool write(std::span<const uint8_t> bytes, size_t& written, std::string* error) override {
        written = 0; std::lock_guard lock(mutex_); if (!io_ready(error)) return false;
        if (!writable_file_object(mode_) || bytes.empty() || bytes.size() > kFileObjectChunk || position_ > INT64_MAX - bytes.size()) {
            if (error) *error = "file write is not an admitted temporary-file range"; return false;
        }
        std::vector<uint8_t> original(bytes.begin(), bytes.end()); FileObjectIntent i; i.api = FileObjectApi::Write; i.offset = position_; i.requested = static_cast<uint32_t>(original.size());
        if (!digest(original, i.digest)) { if (error) *error = "original write bytes could not be fingerprinted"; return false; }
        if (!perform(std::move(i), {}, original) || !pending_result_.values[0]) { if (error) *error = error_; return false; }
        written = pending_result_.transferred; if (error) error->clear(); return true;
    }
    bool seek(uint64_t offset, std::string* error) override {
        std::lock_guard lock(mutex_); if (!io_ready(error)) return false;
        if (offset > INT64_MAX) { if (error) *error = "file seek exceeds its signed offset range"; return false; }
        FileObjectIntent i; i.api = FileObjectApi::Seek; i.offset = offset;
        const bool saved = perform(std::move(i)); if (error) *error = error_; return saved && pending_result_.values[0];
    }
    bool flush(std::string* error) override {
        std::lock_guard lock(mutex_); if (!io_ready(error)) return false;
        if (!writable_file_object(mode_)) { if (error) *error = "read-only source has no flush authority"; return false; }
        const bool saved = call(FileObjectApi::Flush, false); if (error) *error = error_; return saved && pending_result_.values[0];
    }
    bool publish(const std::wstring& leaf, bool replace, std::string* error) override {
        std::lock_guard lock(mutex_); if (!io_ready(error)) return false;
        if (!writable_file_object(mode_) || ((mode_ == FileObjectMode::Staging || mode_ == FileObjectMode::Resume) && replace) || !flushed_ || !valid_file_object_leaf(leaf) || _wcsicmp(leaf.c_str(), preparation_.leaf.c_str()) == 0) {
            if (error) *error = "file publication needs another safe leaf in its original pinned parent"; return false;
        }
        FileObjectIntent i; i.api = FileObjectApi::Publish; i.leaf = leaf; i.replace = replace;
        const bool saved = perform(std::move(i));
        const bool success = saved && nt_ok(pending_result_.values[0]) && nt_ok(pending_result_.io_status);
        const std::string publish_error = error_;
        if (saved && publication_uncertain_) { FileObjectIntent q; q.api = FileObjectApi::QueryName; q.requested = kFileObjectNameCapacity; perform(std::move(q)); }
        if (error) *error = success ? std::string{} : publish_error; return success;
    }
    bool truncate(uint64_t offset, std::string* error) override {
        std::lock_guard lock(mutex_); if (!io_ready(error)) return false;
        if (mode_ != FileObjectMode::Resume || offset > INT64_MAX || !position_known_ || position_ != offset) {
            if (error) *error = "truncate needs its resumed owner at the exact verified prefix"; return false;
        }
        FileObjectIntent i; i.api = FileObjectApi::Truncate; i.offset = offset;
        const bool saved = perform(std::move(i)); if (error) *error = error_;
        return saved && pending_result_.values[0] && pending_result_.values[1] && pending_result_.length == offset;
    }
    bool refresh_identity(std::string* error) override {
        std::lock_guard lock(mutex_); if (!io_ready(error)) return false;
        const bool saved = call(FileObjectApi::QueryIdentity, false); if (error) *error = error_;
        return saved && pending_result_.values[0] && pending_result_.values[1] && pending_result_.values[2];
    }
    void initialize(const std::filesystem::path& parent, const std::wstring& source_leaf, std::string* error) {
        std::lock_guard lock(mutex_); const auto stop = [&] { if (error) *error = error_; };
        if (closed_) { error_ = "original file retired before initialization"; stop(); return; }
        if (observer_.source_binding) {
            if (mode_ != FileObjectMode::Source || !observer_.source_access || !observer_.source_access->ready() ||
                observer_.source_access->preparation() != observer_.source_binding->access ||
                observer_.source_binding->barrier != observer_.cleanup_barrier) {
                error_ = "source file lacks its active original thread access scope"; stop(); return;
            }
        } else {
            HANDLE token = nullptr;
            if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) { CloseHandle(token); error_ = "file owner cannot use an impersonated process"; stop(); return; }
            if (GetLastError() != ERROR_NO_TOKEN) { error_ = "file thread identity cannot be checked"; stop(); return; }
        }
        ControlCleanupContext process; if (!capture_control_cleanup_process(process, &error_)) { stop(); return; }
        preparation_.object_id = observer_.object_id; preparation_.mode = mode_;
        preparation_.cleanup_barrier = observer_.cleanup_barrier;
        preparation_.source_binding = observer_.source_binding;
        preparation_.process = {process.process_id, process.os_session_id, process.process_created, process.store.owner_sid};
        if (observer_.borrow_parent) {
            parent_borrow_ = observer_.borrow_parent(&error_);
            if (!parent_borrow_ || !parent_borrow_->ready()) { if (error_.empty()) error_ = "original file parent borrow is unavailable"; stop(); return; }
            preparation_.borrowed_parent = parent_borrow_->binding();
            if (preparation_.borrowed_parent->process != preparation_.process || preparation_.borrowed_parent->child.object != observer_.object_id ||
                preparation_.borrowed_parent->child.kind != DirectoryChildKind::File) { error_ = "file borrow belongs to another original child/process"; stop(); return; }
            preparation_.parent = preparation_.borrowed_parent->path;
        } else {
        std::error_code ec; const auto absolute = std::filesystem::absolute(std::filesystem::path(unprefix(parent.wstring())), ec).lexically_normal();
        if (ec || absolute.empty()) { error_ = "original file parent cannot be made absolute"; stop(); return; }
        std::vector<std::filesystem::path> paths;
        for (auto p = absolute; !p.empty(); p = p.parent_path()) { paths.push_back(p); if (p == p.root_path()) break; }
        if (paths.empty() || paths.size() > 64) { error_ = "original file parent exceeds its anchor limit"; stop(); return; }
        std::reverse(paths.begin(), paths.end()); anchors_.reserve(paths.size()); preparation_.anchors.reserve(paths.size());
        for (const auto& p : paths) {
            if (closed_ || (observer_.source_access && !observer_.source_access->ready())) { error_ = "source access retired while pinning its original parent"; stop(); return; }
            HANDLE h = CreateFileW(system_path(p).c_str(), FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h == INVALID_HANDLE_VALUE) { error_ = "cannot pin the original file parent"; stop(); return; }
            anchors_.push_back(bits(h)); FileObjectResult r; query(h, r, 0);
            // Directory length is not a prerequisite for a parent anchor.
            if (!r.values[0] || !r.values[1] || !(r.identity.attributes & FILE_ATTRIBUTE_DIRECTORY) || (r.identity.attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                error_ = "original file parent is unverified or a reparse point"; stop(); return;
            }
            preparation_.anchors.push_back({bits(h), r.identity});
        }
        const DWORD size = GetFinalPathNameByHandleW(handle(anchors_.back()), nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        std::vector<wchar_t> canonical(size + 1); const DWORD length = size ? GetFinalPathNameByHandleW(handle(anchors_.back()), canonical.data(),
            static_cast<DWORD>(canonical.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS) : 0;
        if (!length || length >= canonical.size()) { error_ = "original file parent path cannot be captured"; stop(); return; }
        preparation_.parent = unprefix(std::wstring(canonical.data(), length));
        }
        preparation_.receive_binding = observer_.receive_binding;
        preparation_.sidecar_binding = observer_.sidecar_binding;
        preparation_.leaf = !temporary_file_object(mode_) ? source_leaf : L"chast-file-" + std::wstring(observer_.object_id.begin(), observer_.object_id.end());
        path_ = (std::filesystem::path(preparation_.parent) / preparation_.leaf).wstring(); system_path_ = system_path(path_); cleanup_system_path_ = system_path_;
        const auto ntdll = GetModuleHandleW(L"ntdll.dll"); open_ = reinterpret_cast<OpenRelative>(GetProcAddress(ntdll, "NtCreateFile"));
        rename_ = reinterpret_cast<SetRelative>(GetProcAddress(ntdll, "NtSetInformationFile"));
        status_error_ = reinterpret_cast<StatusError>(GetProcAddress(ntdll, "RtlNtStatusToDosError"));
        if (!open_ || !rename_ || !status_error_) { error_ = "relative original file open/rename API is unavailable"; stop(); return; }
        try { prepared_ = observer_.prepare_owner(preparation_); } catch (...) {}
        if (!prepared_) { error_ = "original file preparation was not acknowledged"; stop(); return; }
        if (call(FileObjectApi::Open, false) && opened_) call(FileObjectApi::QueryIdentity, false);
        initialized_ = opened_ && identity_known_ && !pending_ && !fatal_; stop();
    }
    FileObjectCleanupStatus cleanup() override {
        close_admission(); std::unique_lock lock(mutex_, std::try_to_lock); if (!lock.owns_lock()) return status();
        if (!recover()) return status_locked();
        if (!open_known_) {
            if (!open_failed_) return status_locked();
            if (probe_ && (!call(FileObjectApi::CloseProbe, true) || probe_)) return status_locked();
            if (!call(FileObjectApi::Probe, true) || !open_known_) return status_locked();
        }
        if (opened_) {
            if (!identity_known_ && (!call(FileObjectApi::QueryIdentity, true) || !identity_known_)) return status_locked();
            if (publication_uncertain_) {
                FileObjectIntent q; q.api = FileObjectApi::QueryName; q.cleanup = true; q.requested = kFileObjectNameCapacity;
                if (!perform(std::move(q)) || publication_uncertain_) return status_locked();
            }
            if (temporary_file_object(mode_) && (!published_ || mode_ == FileObjectMode::Staging) && !deleted_ && (!call(FileObjectApi::Delete, true) || !deleted_)) return status_locked();
            if (file_ && (!call(FileObjectApi::Close, true) || file_)) return status_locked();
            if (temporary_file_object(mode_) && (!published_ || mode_ == FileObjectMode::Staging)) {
                if (probe_ && (!call(FileObjectApi::CloseProbe, true) || probe_)) return status_locked();
                if (!resolved_ && (!call(FileObjectApi::Probe, true) || !resolved_)) return status_locked();
                if (probe_) return status_locked();
            }
        }
        for (size_t n = anchors_.size(); n; --n) if (anchors_[n - 1]) {
            if (prepared_) { FileObjectIntent i; i.api = FileObjectApi::CloseAnchor; i.cleanup = true; i.anchor = static_cast<uint32_t>(n - 1);
                if (!perform(std::move(i)) || anchors_[n - 1]) return status_locked(); }
            else { if (!CloseHandle(handle(anchors_[n - 1]))) { error_ = "unprepared original file anchor could not close"; return status_locked(); } anchors_[n - 1] = 0; }
        }
        error_.clear(); return status_locked();
    }
};
}
bool valid_file_object_leaf(const std::wstring& s) {
    if (s.empty() || s.size() > 255 || s == L"." || s == L".." || s.back() == L'.' || s.back() == L' ') return false;
    for (size_t n = 0; n < s.size(); ++n) {
        const auto c = static_cast<uint32_t>(s[n]);
        if (c < 32 || c > 0xffff || std::wstring_view(L"\\/:*?\"<>|").find(s[n]) != std::wstring_view::npos || (c >= 0xdc00 && c <= 0xdfff)) return false;
        if (c >= 0xd800 && c <= 0xdbff && (++n == s.size() || s[n] < 0xdc00 || s[n] > 0xdfff)) return false;
    }
    auto stem = s.substr(0, s.find(L'.')); for (auto& c : stem) if (c >= L'a' && c <= L'z') c -= L'a' - L'A';
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" ||
        (stem.size() == 4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) && stem[3] >= L'1' && stem[3] <= L'9')) return false;
    return true;
}
FileObjectNameDisposition file_object_name_disposition(const FileObjectPreparation& p, const std::wstring& attempted, const std::wstring& original_name) {
    const auto name = unprefix(original_name);
    const auto temporary = (std::filesystem::path(p.parent) / p.leaf).wstring();
    const auto published = (std::filesystem::path(p.parent) / attempted).wstring();
    if (name == temporary) return FileObjectNameDisposition::Temporary;
    if (!attempted.empty() && name == published) return FileObjectNameDisposition::Published;
    return FileObjectNameDisposition::Unknown;
}
std::shared_ptr<IObservedFileObject> create_observed_file_object(const std::filesystem::path& parent, FileObjectMode mode,
    const std::wstring& source_leaf, FileObjectObserver observer, std::string* error, FileObjectApiProvider api) {
    if (error) error->clear();
    if ((!writable_file_object(mode) && mode != FileObjectMode::Source) || (mode == FileObjectMode::Staging && (!observer.borrow_parent || !observer.cleanup_barrier)) ||
        (!temporary_file_object(mode) ? !valid_file_object_leaf(source_leaf) : !source_leaf.empty()) || observer.object_id.empty() ||
        !observer.retain_original || !observer.prepare_owner || !observer.prepare || !observer.not_submitted || !observer.complete || !observer.recover_cleanup) {
        if (error) *error = "original file needs a valid mode/leaf and durable observer"; return {};
    }
    if (observer.borrow_parent ? !parent.empty() : parent.empty()) { if (error) *error = "file factory parent does not match its original borrowed/path mode"; return {}; }
    auto backend = std::make_shared<ObservedFileObject>(mode, observer, std::move(api));
    bool retained = false; try { retained = observer.retain_original(backend); } catch (...) {}
    if (!retained) { backend->close_admission(); if (error) *error = "original file retention was not acknowledged"; return backend; }
    try { backend->initialize(parent, source_leaf, error); } catch (...) { if (error) *error = "original file initialization failed; retain its cleanup owner"; }
    return backend;
}
std::shared_ptr<IObservedFileObject> create_observed_child_file_object(FileObjectMode mode, const std::wstring& source_leaf,
    FileObjectObserver observer, std::string* error, FileObjectApiProvider api) {
    if (!observer.borrow_parent) { if (error) *error = "child file needs its original parent borrower"; return {}; }
    return create_observed_file_object({}, mode, source_leaf, std::move(observer), error, std::move(api));
}
}
