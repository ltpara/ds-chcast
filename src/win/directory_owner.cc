#define NOMINMAX
#include "chast/directory_owner.h"
#include "chast/control_cleanup_journal.h"
#include "chast/control_cleanup_directory_borrow.h"
#include "chast/file_owner.h"
#include <windows.h>
#include <winternl.h>
#include <algorithm>
#include <atomic>
#include <mutex>

namespace chast {
namespace {
using CreateRelative = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
    PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
using StatusError = ULONG(NTAPI*)(NTSTATUS);
uint64_t bits(HANDLE h) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h)); }
HANDLE handle(uint64_t h) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h)); }
uint64_t time_bits(FILETIME t) { return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; }
std::wstring system_path(const std::filesystem::path& path) {
    const auto text = path.wstring();
    if (text.starts_with(L"\\\\?\\")) return text;
    return text.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + text.substr(2) : L"\\\\?\\" + text;
}
std::wstring unprefix(std::wstring text) {
    if (text.starts_with(L"\\\\?\\UNC\\")) return L"\\\\" + text.substr(8);
    if (text.starts_with(L"\\\\?\\")) text.erase(0, 4);
    return text;
}
void query(HANDLE h, DirectoryResult& r, unsigned first) {
    FILE_ID_INFO id{}; BY_HANDLE_FILE_INFORMATION info{};
    r.values[first] = GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof(id));
    r.errors[first] = r.values[first] ? 0 : GetLastError();
    r.values[first + 1] = GetFileInformationByHandle(h, &info);
    r.errors[first + 1] = r.values[first + 1] ? 0 : GetLastError();
    r.executed |= static_cast<uint8_t>(3u << first);
    if (r.values[first]) { r.identity.volume = id.VolumeSerialNumber; std::copy(std::begin(id.FileId.Identifier), std::end(id.FileId.Identifier), r.identity.file_id.begin()); }
    if (r.values[first + 1]) { r.identity.created = time_bits(info.ftCreationTime); r.identity.attributes = info.dwFileAttributes; r.identity.links = info.nNumberOfLinks; }
}
class OriginalDirectoryBorrow final : public IOriginalDirectoryBorrow {
    const DirectoryBorrowBinding binding_;
    DirectoryBorrowObserver observer_;
    std::shared_ptr<IObservedDirectory> parent_;
    std::atomic<bool> ready_{false}, released_{false};
    std::mutex mutex_;
public:
    OriginalDirectoryBorrow(DirectoryBorrowBinding b, DirectoryBorrowObserver o, std::shared_ptr<IObservedDirectory> parent)
        : binding_(std::move(b)), observer_(std::move(o)), parent_(std::move(parent)) {}
    void prepare() { try { ready_ = observer_.prepare(binding_); } catch (...) {} }
    const DirectoryBorrowBinding& binding() const override { return binding_; }
    bool ready() const override { return ready_ && !released_; }
    bool released() const override { return released_; }
    bool finish(std::string* error) override {
        std::lock_guard lock(mutex_); if (error) error->clear(); if (released_) return true;
        bool done = false; try { done = observer_.complete(binding_); } catch (...) {}
        if (!done) { if (error) *error = "original child borrow has no acknowledged durable native proof"; return false; }
        ready_ = false; released_ = true; parent_.reset(); observer_ = {}; return true;
    }
};
class ObservedDirectory final : public IObservedDirectory, public std::enable_shared_from_this<ObservedDirectory> {
    DirectoryObserver observer_;
    DirectoryApiProvider api_;
    DirectoryPreparation preparation_;
    std::wstring path_, system_path_;
    std::vector<uint64_t> anchors_;
    std::shared_ptr<IOriginalDirectoryBorrow> parent_borrow_;
    std::vector<std::shared_ptr<OriginalDirectoryBorrow>> children_;
    std::vector<std::shared_ptr<ControlCleanupDirectoryBorrowJournal>> child_plans_;
    uint64_t root_ = 0, probe_ = 0, sequence_ = 0;
    CreateRelative create_ = nullptr;
    StatusError status_error_ = nullptr;
    DirectoryIntent pending_intent_;
    DirectoryResult pending_result_;
    DirectoryIdentity identity_;
    mutable std::mutex mutex_;
    std::atomic<bool> closed_{false};
    bool prepared_ = false, pending_ = false, returned_ = false, submitted_ = false, fatal_ = false;
    bool creation_known_ = true, created_ = false, identity_known_ = false, create_failed_ = false;
    bool deleted_ = false, resolved_ = false, initialized_ = false;
    std::string error_;
    uint64_t parent_handle() const { return preparation_.borrowed_parent ? preparation_.borrowed_parent->root.handle : anchors_.back(); }
    bool children_closed() const {
        return std::all_of(children_.begin(), children_.end(), [](const auto& child) { return child->released(); }) &&
            std::all_of(child_plans_.begin(), child_plans_.end(), [](const auto& plan) { return plan->verified(); });
    }
    DirectoryCleanupStatus status_locked() const {
        DirectoryCleanupStatus s; s.object_id = observer_.object_id; s.sequence = sequence_; s.observed = true;
        s.ordinary_closed = closed_; s.effects_known = !pending_ && !fatal_; s.error = error_;
        s.creation_known = creation_known_; s.created = created_; s.identity_known = identity_known_; s.identity = identity_;
        s.delete_accepted = deleted_; s.root_closed = !root_; s.probe_closed = !probe_; s.namespace_resolved = resolved_;
        s.anchors_closed = std::all_of(anchors_.begin(), anchors_.end(), [](auto h) { return !h; });
        s.children_closed = children_closed();
        return s;
    }
    DirectoryResult native(const DirectoryIntent& i) {
        if (api_) if (auto result = api_(i)) return *result;
        DirectoryResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.executed = 1;
        switch (i.api) {
        case DirectoryApi::Create: {
            UNICODE_STRING name{}; name.Buffer = preparation_.leaf.data();
            name.Length = static_cast<USHORT>(preparation_.leaf.size() * sizeof(wchar_t)); name.MaximumLength = name.Length;
            OBJECT_ATTRIBUTES attributes{}; attributes.Length = sizeof(attributes); attributes.RootDirectory = handle(i.handle);
            attributes.ObjectName = &name; attributes.Attributes = OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE;
            IO_STATUS_BLOCK io{}; HANDLE created = nullptr;
            const auto status = create_(&created, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | DELETE | SYNCHRONIZE,
                &attributes, &io, nullptr, FILE_ATTRIBUTE_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_CREATE,
                FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, nullptr, 0);
            r.values[0] = static_cast<uint32_t>(status); r.errors[0] = status < 0 ? status_error_(status) : 0;
            r.handle = bits(created); r.information = io.Information; r.io_status = static_cast<uint32_t>(io.Status); return r;
        }
        case DirectoryApi::QueryIdentity: query(handle(i.handle), r, 0); break;
        case DirectoryApi::Delete: {
            FILE_DISPOSITION_INFO disposition{TRUE};
            r.values[0] = SetFileInformationByHandle(handle(i.handle), FileDispositionInfo, &disposition, sizeof(disposition));
            r.errors[0] = r.values[0] ? 0 : GetLastError(); break;
        }
        case DirectoryApi::CloseRoot: case DirectoryApi::CloseProbe: case DirectoryApi::CloseAnchor:
            r.values[0] = CloseHandle(handle(i.handle)); r.errors[0] = r.values[0] ? 0 : GetLastError(); break;
        case DirectoryApi::Probe: {
            const auto current = CreateFileW(system_path_.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            r.values[0] = current != INVALID_HANDLE_VALUE; r.errors[0] = r.values[0] ? 0 : GetLastError();
            r.handle = r.values[0] ? bits(current) : 0;
            if (r.values[0]) {
                query(current, r, 1); r.values[3] = CloseHandle(current); r.errors[3] = r.values[3] ? 0 : GetLastError(); r.executed |= 8;
            }
            break;
        }
        }
        return r;
    }
    void outcome(const DirectoryIntent& i, const DirectoryResult& r) {
        error_.clear();
        const auto failed = [&](uint32_t e) { error_ = "original directory API remains unresolved (Windows error " + std::to_string(e) + ")"; };
        switch (i.api) {
        case DirectoryApi::Create:
            if (static_cast<int32_t>(r.values[0]) < 0 && !r.handle) {
                create_failed_ = true; creation_known_ = r.values[0] == 0xc0000035u; failed(r.errors[0]);
            }
            else if (static_cast<int32_t>(r.values[0]) >= 0 && static_cast<int32_t>(r.io_status) >= 0 && r.information == FILE_CREATED && r.handle && r.handle != UINT64_MAX &&
                (!preparation_.borrowed_parent || r.handle != preparation_.borrowed_parent->root.handle) &&
                std::none_of(anchors_.begin(), anchors_.end(), [&](auto h) { return h == r.handle; })) {
                root_ = r.handle; creation_known_ = created_ = true;
            } else { fatal_ = true; error_ = "original directory creation did not return an unambiguous created handle"; }
            break;
        case DirectoryApi::QueryIdentity:
            if (r.values[0] && r.values[1] && r.identity.created &&
                std::any_of(r.identity.file_id.begin(), r.identity.file_id.end(), [](auto b) { return b; }) &&
                (r.identity.attributes & FILE_ATTRIBUTE_DIRECTORY) && !(r.identity.attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                if ((preparation_.borrowed_parent && preparation_.borrowed_parent->root.identity.same_object(r.identity)) ||
                    (identity_known_ && !identity_.same_object(r.identity))) { fatal_ = true; error_ = "original directory handle identity changed or aliases its borrowed parent"; }
                else { identity_ = r.identity; identity_known_ = true; }
            } else if (r.values[0] && r.values[1]) error_ = "original directory identity is not a verified plain directory";
            else failed(r.values[0] ? r.errors[1] : r.errors[0]);
            break;
        case DirectoryApi::Delete: if (r.values[0]) deleted_ = true; else failed(r.errors[0]); break;
        case DirectoryApi::CloseRoot: if (r.values[0]) root_ = 0; else failed(r.errors[0]); break;
        case DirectoryApi::CloseProbe: if (r.values[0]) probe_ = 0; else failed(r.errors[0]); break;
        case DirectoryApi::CloseAnchor: if (r.values[0]) anchors_[i.anchor] = 0; else failed(r.errors[0]); break;
        case DirectoryApi::Probe:
            if (!r.values[0]) {
                resolved_ = r.errors[0] == ERROR_FILE_NOT_FOUND || r.errors[0] == ERROR_PATH_NOT_FOUND;
                if (!created_ && create_failed_ && resolved_) creation_known_ = true;
                if (!resolved_) failed(r.errors[0]);
            } else {
                probe_ = r.values[3] ? 0 : r.handle;
                resolved_ = created_ && r.values[1] && r.values[2] && !identity_.same_object(r.identity);
                if (!r.values[3]) failed(r.errors[3]);
                else if (!r.values[1] || !r.values[2]) failed(r.values[1] ? r.errors[2] : r.errors[1]);
                else if (!resolved_) error_ = created_ ? "the original directory is still present after its delete request" :
                    "failed creation left an unowned path; preserve evidence for trusted adjudication";
            }
            break;
        }
    }
    bool perform(DirectoryApi api, bool cleanup, uint32_t anchor = 0) {
        if (pending_ || fatal_ || sequence_ == UINT64_MAX) return false;
        if (!cleanup && closed_) { error_ = "directory ordinary admission is closed"; return false; }
        const auto value = api == DirectoryApi::Create ? parent_handle() : api == DirectoryApi::Probe ? 0 :
            api == DirectoryApi::CloseAnchor ? anchors_[anchor] : api == DirectoryApi::CloseProbe ? probe_ : root_;
        DirectoryIntent i{observer_.object_id, sequence_ + 1, value, api, anchor, cleanup};
        pending_intent_ = i; pending_ = true; returned_ = submitted_ = false; sequence_ = i.sequence;
        bool authorized = false; try { authorized = observer_.prepare(i); } catch (...) {}
        if (!authorized || (!cleanup && closed_)) {
            try { observer_.not_submitted(i); } catch (...) {}
            error_ = "directory API was not submitted; its original intent requires retirement"; return false;
        }
        if (api == DirectoryApi::Create) creation_known_ = false;
        submitted_ = true;
        try { pending_result_ = native(i); } catch (...) { error_ = "original directory API did not return its result"; return false; }
        returned_ = true;
        if (pending_result_.sequence != i.sequence || pending_result_.api != api) { fatal_ = true; error_ = "directory provider returned another API result"; return false; }
        outcome(i, pending_result_);
        bool saved = false; try { saved = observer_.complete(pending_result_); } catch (...) {}
        if (!saved) { error_ = "original directory API result has not been persisted"; return false; }
        pending_ = false; return !fatal_;
    }
    bool recover() {
        if (fatal_) return false;
        if (pending_) {
            try { if (returned_) observer_.complete(pending_result_); else if (!submitted_) observer_.not_submitted(pending_intent_); } catch (...) {}
        }
        DirectoryRecovery recovery = DirectoryRecovery::Blocked;
        try { recovery = observer_.recover_cleanup(sequence_); } catch (...) {}
        if (recovery == DirectoryRecovery::Blocked) { error_ = "original directory journal cannot reconcile its exact outcome"; return false; }
        if (recovery == DirectoryRecovery::NoPreparation && (sequence_ || created_)) { fatal_ = true; error_ = "created directory lost its original preparation"; return false; }
        prepared_ = recovery == DirectoryRecovery::Retiring; pending_ = false; error_.clear(); return true;
    }
public:
    ObservedDirectory(DirectoryObserver observer, DirectoryApiProvider api) : observer_(std::move(observer)), api_(std::move(api)) {}
    // Native handles remain owned until explicit recorded closure. Destroying
    // a lost producer cannot manufacture closure or delete a pending root.
    const std::wstring& path() const override { return path_; }
    bool ready() const override {
        std::unique_lock lock(mutex_, std::try_to_lock);
        return lock.owns_lock() && initialized_ && !closed_ && !pending_ && !fatal_ && created_ && identity_known_;
    }
    void close_admission() override { closed_ = true; }
    bool watch_borrow(const std::shared_ptr<ControlCleanupDirectoryBorrowJournal>& plan) override {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock() || !plan || closed_ || !initialized_ || pending_ || fatal_ || deleted_ || !root_ ||
            std::any_of(child_plans_.begin(), child_plans_.end(), [&](const auto& p) { return p->resource_id() == plan->resource_id(); })) return false;
        child_plans_.push_back(plan); return true;
    }
    std::shared_ptr<IOriginalDirectoryBorrow> borrow_child(DirectoryBorrowObserver observer, std::string* error) override {
        std::unique_lock lock(mutex_, std::try_to_lock); if (error) error->clear();
        if (!lock.owns_lock() || closed_ || !initialized_ || pending_ || fatal_ || deleted_ || !root_ || !identity_known_ ||
            !observer.prepare || !observer.complete || std::none_of(child_plans_.begin(), child_plans_.end(), [&](const auto& p) { return p->resource_id() == observer.resource && p->object_id() == observer.object; })) {
            if (error) *error = "original parent is unavailable or has no registered child lease"; return {};
        }
        DirectoryBorrowBinding b; b.resource = observer.resource; b.object = observer.object; b.parent_resource = observer.parent_resource;
        b.parent_object = observer_.object_id; b.child = observer.child; b.process = preparation_.process; b.root = {root_, identity_}; b.path = path_;
        std::vector<uint8_t> checked; if (!encode_directory_borrow_binding(b, checked, error)) return {};
        auto child = std::make_shared<OriginalDirectoryBorrow>(std::move(b), std::move(observer), shared_from_this());
        children_.push_back(child); child->prepare();
        if (!child->ready() && error) *error = "original child lease preparation was not acknowledged"; return child;
    }
    DirectoryCleanupStatus status() const override {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (lock.owns_lock()) return status_locked();
        DirectoryCleanupStatus s; s.object_id = observer_.object_id; s.observed = true; s.ordinary_closed = closed_; s.calling = true; s.children_closed = false; return s;
    }
    void initialize(const std::filesystem::path& input, std::string* error) {
        std::lock_guard lock(mutex_);
        const auto stop = [&] { if (error) *error = error_; };
        if (closed_) { error_ = "directory owner retired before initialization"; stop(); return; }
        HANDLE token = nullptr;
        if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) { CloseHandle(token); error_ = "directory owner cannot use an impersonated process identity"; stop(); return; }
        if (GetLastError() != ERROR_NO_TOKEN) { error_ = "directory thread identity cannot be checked"; stop(); return; }
        ControlCleanupContext process;
        if (!capture_control_cleanup_process(process, &error_)) { stop(); return; }
        preparation_.object_id = observer_.object_id; preparation_.process = {process.process_id, process.os_session_id, process.process_created, process.store.owner_sid};
        preparation_.cleanup_barrier = observer_.cleanup_barrier;
        if (observer_.borrow_parent) {
            parent_borrow_ = observer_.borrow_parent(&error_);
            if (!parent_borrow_ || !parent_borrow_->ready()) { if (error_.empty()) error_ = "original directory parent borrow is unavailable"; stop(); return; }
            preparation_.borrowed_parent = parent_borrow_->binding();
            if (preparation_.borrowed_parent->process != preparation_.process || preparation_.borrowed_parent->child.object != observer_.object_id ||
                preparation_.borrowed_parent->child.kind != DirectoryChildKind::Directory) { error_ = "directory borrow belongs to another original child/process"; stop(); return; }
            preparation_.parent = preparation_.borrowed_parent->path;
        } else {
        std::error_code ec; const auto absolute = std::filesystem::absolute(std::filesystem::path(unprefix(input.wstring())), ec).lexically_normal();
        if (ec || absolute.empty()) { error_ = "directory parent cannot be made absolute"; stop(); return; }
        std::vector<std::filesystem::path> paths;
        for (auto p = absolute; !p.empty(); p = p.parent_path()) { paths.push_back(p); if (p == p.root_path()) break; }
        if (paths.size() > 64) { error_ = "directory parent exceeds the anchor limit"; stop(); return; }
        std::reverse(paths.begin(), paths.end()); anchors_.reserve(paths.size()); preparation_.anchors.reserve(paths.size());
        for (const auto& p : paths) {
            const auto h = CreateFileW(system_path(p).c_str(), FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h == INVALID_HANDLE_VALUE) { error_ = "cannot pin the original directory parent"; stop(); return; }
            anchors_.push_back(bits(h)); DirectoryResult r; query(h, r, 0);
            if (!r.values[0] || !r.values[1] || !(r.identity.attributes & FILE_ATTRIBUTE_DIRECTORY) || (r.identity.attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                error_ = "directory parent is unverified or a reparse point"; stop(); return;
            }
            preparation_.anchors.push_back({bits(h), r.identity});
        }
        const DWORD size = GetFinalPathNameByHandleW(handle(anchors_.back()), nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        std::vector<wchar_t> canonical(size + 1);
        const DWORD length = size ? GetFinalPathNameByHandleW(handle(anchors_.back()), canonical.data(), static_cast<DWORD>(canonical.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS) : 0;
        if (!length || length >= canonical.size()) { error_ = "pinned directory parent path cannot be captured"; stop(); return; }
        preparation_.parent = unprefix(std::wstring(canonical.data(), length));
        }
        preparation_.named_child = !observer_.child_name.empty();
        preparation_.leaf = preparation_.named_child ? observer_.child_name : L"chast-directory-" + std::wstring(observer_.object_id.begin(), observer_.object_id.end());
        path_ = (std::filesystem::path(preparation_.parent) / preparation_.leaf).wstring(); system_path_ = system_path(path_);
        const auto ntdll = GetModuleHandleW(L"ntdll.dll");
        create_ = reinterpret_cast<CreateRelative>(GetProcAddress(ntdll, "NtCreateFile"));
        status_error_ = reinterpret_cast<StatusError>(GetProcAddress(ntdll, "RtlNtStatusToDosError"));
        if (!create_ || !status_error_) { error_ = "relative directory creation API is unavailable"; stop(); return; }
        try { prepared_ = observer_.prepare_owner(preparation_); } catch (...) {}
        if (!prepared_) { error_ = "directory preparation was not acknowledged"; stop(); return; }
        if (perform(DirectoryApi::Create, false) && created_) perform(DirectoryApi::QueryIdentity, false);
        initialized_ = created_ && identity_known_ && !pending_ && !fatal_; stop();
    }
    DirectoryCleanupStatus cleanup() override {
        close_admission(); std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return status();
        if (!recover()) return status_locked();
        if (std::all_of(child_plans_.begin(), child_plans_.end(), [](const auto& plan) { return plan->verified(); }))
            for (const auto& child : children_) if (!child->released()) child->finish(nullptr);
        if (!children_closed()) { error_ = "original directory child leases remain pending"; return status_locked(); }
        if (!creation_known_) {
            if (!create_failed_) return status_locked();
            if (probe_ && (!perform(DirectoryApi::CloseProbe, true) || probe_)) return status_locked();
            if (!perform(DirectoryApi::Probe, true) || !creation_known_) return status_locked();
        }
        if (created_) {
            if (!identity_known_ && (!perform(DirectoryApi::QueryIdentity, true) || !identity_known_)) return status_locked();
            if (!deleted_ && (!perform(DirectoryApi::Delete, true) || !deleted_)) return status_locked();
            if (root_ && (!perform(DirectoryApi::CloseRoot, true) || root_)) return status_locked();
            if (probe_ && (!perform(DirectoryApi::CloseProbe, true) || probe_)) return status_locked();
            if (!resolved_ && (!perform(DirectoryApi::Probe, true) || !resolved_)) return status_locked();
            // A successful replacement-identity check can still leave its
            // original probe handle open. It must settle before any anchor
            // intent, even when the original namespace is already resolved.
            if (probe_) return status_locked();
        }
        for (size_t n = anchors_.size(); n != 0; --n) if (anchors_[n - 1]) {
            if (prepared_) { if (!perform(DirectoryApi::CloseAnchor, true, static_cast<uint32_t>(n - 1)) || anchors_[n - 1]) return status_locked(); }
            else {
                // Read-only anchors were acquired before any preparation or
                // namespace effect; retain each failed actual close for retry.
                if (!CloseHandle(handle(anchors_[n - 1]))) { error_ = "unprepared directory read anchor could not close"; return status_locked(); }
                anchors_[n - 1] = 0;
            }
        }
        error_.clear(); return status_locked();
    }
};
}
std::shared_ptr<IObservedDirectory> create_observed_directory(const std::filesystem::path& parent,
    DirectoryObserver observer, std::string* error, DirectoryApiProvider api) {
    if (error) error->clear();
    if (observer.object_id.empty() || !observer.retain_original || !observer.prepare_owner || !observer.prepare ||
        !observer.not_submitted || !observer.complete || !observer.recover_cleanup || (observer.borrow_parent ? !parent.empty() : parent.empty()) ||
        (!observer.child_name.empty() && (!observer.borrow_parent || !valid_file_object_leaf(observer.child_name)))) {
        if (error) *error = "directory creation requires its original durable observer"; return {};
    }
    auto backend = std::make_shared<ObservedDirectory>(observer, std::move(api));
    bool retained = false; try { retained = observer.retain_original(backend); } catch (...) {}
    if (!retained) { backend->close_admission(); if (error) *error = "directory owner retention was not acknowledged"; return backend; }
    try { backend->initialize(parent, error); }
    catch (...) { if (error) *error = "directory initialization failed; its original owner remains retained"; }
    return backend;
}
std::shared_ptr<IObservedDirectory> create_observed_child_directory(DirectoryObserver observer, std::string* error, DirectoryApiProvider api) {
    if (!observer.borrow_parent) { if (error) *error = "child directory needs its original parent borrower"; return {}; }
    return create_observed_directory({}, std::move(observer), error, std::move(api));
}
}
