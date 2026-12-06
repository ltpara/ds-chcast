#define NOMINMAX
#include <windows.h>
#include "chast/control_cleanup_file_tree.h"
#include <map>
#include <mutex>

namespace chast {
namespace {
bool fail(std::string* error, const char* message) { if (error) *error = message; return false; }
bool wide(const std::string& value, std::wstring& out) {
    out.clear(); if (value.empty()) return true;
    if (value.size() > INT_MAX) return false;
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
    if (!size) return false;
    out.resize(size); return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), out.data(), size) == size;
}
struct PathLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        if (a.empty() || b.empty()) return a.size() < b.size();
        return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_LESS_THAN;
    }
};
}
struct ControlCleanupFileTree::Impl {
    struct Directory {
        std::shared_ptr<ControlCleanupDirectoryJournal> journal;
        std::shared_ptr<IObservedDirectory> original;
    };
    std::shared_ptr<ControlCleanupAdmission> admission;
    std::shared_ptr<ControlCleanupBarrierJournal> barrier;
    DirectoryApiProvider directory_api;
    FileObjectApiProvider file_api;
    std::map<std::wstring, Directory, PathLess> directories;
    std::string root, generation = generate_control_cleanup_id();
    mutable std::mutex mutex;
    Directory* ensure(const std::string& relative, std::string* error) {
        std::string sanitized; std::wstring path;
        if (!sanitize_received_directory(relative, sanitized) || sanitized != relative || !wide(relative, path)) {
            fail(error, "tree directory must contain exact safe UTF-8 components"); return nullptr;
        }
        auto parent = directories.find(L"");
        if (parent == directories.end() || !parent->second.original || !parent->second.original->ready()) {
            fail(error, "original tree root is not ready for another child"); return nullptr;
        }
        size_t start = 0;
        while (start < path.size()) {
            const size_t slash = path.find(L'/', start), end = slash == std::wstring::npos ? path.size() : slash;
            const auto key = path.substr(0, end), leaf = path.substr(start, end - start);
            auto child = directories.find(key);
            if (child == directories.end()) {
                if (directories.size() >= 32768) { fail(error, "original tree directory limit was reached"); return nullptr; }
                DirectoryObserver observer; Directory node;
                const bool prepared = admission->prepare_directory(ControlCleanupResourceKind::ClipboardStaging, observer,
                    node.journal, error, parent->second.journal, barrier, leaf);
                // A failed original preparation stays reserved, including a
                // lost acknowledgement; another path lookup cannot replay it.
                child = directories.emplace(key, std::move(node)).first;
                if (!prepared) return nullptr;
                child->second.original = create_observed_child_directory(std::move(observer), error, directory_api);
                if (!admission->accept_directory(child->second.journal, child->second.original, error)) return nullptr;
            }
            if (!child->second.original || !child->second.original->ready()) {
                const auto status = child->second.original ? child->second.original->status() : DirectoryCleanupStatus{};
                fail(error, status.error.empty() ? "original named directory remains pending; existing paths cannot replace it" : status.error.c_str()); return nullptr;
            }
            parent = child;
            start = end + 1;
        }
        return &parent->second;
    }
};
ControlCleanupFileTree::ControlCleanupFileTree(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ControlCleanupFileTree::~ControlCleanupFileTree() = default;
std::shared_ptr<ControlCleanupFileTree> ControlCleanupFileTree::create(const std::shared_ptr<ControlCleanupAdmission>& admission,
    const std::filesystem::path& base, const std::shared_ptr<ControlCleanupBarrierJournal>& barrier,
    std::string* error, DirectoryApiProvider directory_api, FileObjectApiProvider file_api) {
    if (error) error->clear();
    if (!admission || !barrier || base.empty()) { fail(error, "file tree needs its original admission, base and lifetime barrier"); return {}; }
    auto impl = std::make_unique<Impl>(); impl->admission = admission; impl->barrier = barrier;
    impl->directory_api = std::move(directory_api); impl->file_api = std::move(file_api);
    auto tree = std::shared_ptr<ControlCleanupFileTree>(new ControlCleanupFileTree(std::move(impl)));
    auto& root = tree->impl_->directories[L""]; DirectoryObserver observer;
    if (!admission->prepare_directory(ControlCleanupResourceKind::ClipboardStaging, observer, root.journal, error, {}, barrier)) return tree;
    root.original = create_observed_directory(base, std::move(observer), error, tree->impl_->directory_api);
    if (root.original) { const auto path = std::filesystem::path(root.original->path()).u8string(); tree->impl_->root.assign(path.begin(), path.end()); }
    if (!admission->accept_directory(root.journal, root.original, error) || !root.original || !root.original->ready()) {
        if (error && error->empty()) *error = "original file tree root creation remains pending";
    }
    return tree;
}
bool ControlCleanupFileTree::ready() const {
    std::unique_lock lock(impl_->mutex, std::try_to_lock); if (!lock.owns_lock()) return false;
    const auto root = impl_->directories.find(L"");
    return root != impl_->directories.end() && root->second.original && root->second.original->ready();
}
const std::string& ControlCleanupFileTree::directory() const { return impl_->root; }
const std::string& ControlCleanupFileTree::generation() const { return impl_->generation; }
bool ControlCleanupFileTree::ensure_directory(const std::string& relative, std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex); return impl_->ensure(relative, error) != nullptr;
}
std::unique_ptr<FileReceiver> ControlCleanupFileTree::receive(const FileReceiveOptions& options, std::string* error, FileCleanupObservation* cleanup) {
    if (error) error->clear(); if (cleanup) *cleanup = {};
    if (options.directory != impl_->root || options.allow_resume || options.overwrite || !options.transfer_id || options.size > INT64_MAX) {
        fail(error, "tree receive must name its original root and supported original offer"); return {};
    }
    if (options.cancelled && options.cancelled()) { fail(error, "original tree receive was cancelled before preparation"); return {}; }
    FileReceiveOfferBinding offer; offer.transfer_id = options.transfer_id; offer.generation = impl_->generation;
    offer.size = options.size; offer.digest = options.sha256;
    if (!wide(sanitize_received_name(options.name), offer.final_leaf)) { fail(error, "tree receive name is not valid UTF-8"); return {}; }
    FileObjectObserver file_observer; FileReceiveObserver observer;
    std::shared_ptr<ControlCleanupFileJournal> file; std::shared_ptr<ControlCleanupReceiveJournal> receive;
    std::shared_ptr<ControlCleanupDirectoryJournal> parent_journal, sidecar_parent;
    {
        std::lock_guard lock(impl_->mutex); const auto parent = impl_->ensure(options.relative_path, error); if (!parent) return {};
        parent_journal = parent->journal;
        sidecar_parent = impl_->directories.at(L"").journal;
    }
    if (options.cancelled && options.cancelled()) { fail(error, "original tree receive was cancelled before file preparation"); return {}; }
    if (!impl_->admission->prepare_staging_receive(offer, parent_journal, impl_->barrier, file_observer, file, observer, receive, error, true, impl_->file_api, sidecar_parent)) return {};
    return FileReceiver::create_observed(options, std::move(observer),
        [file_observer = std::move(file_observer), api = impl_->file_api](auto error) mutable {
            return create_observed_child_file_object(FileObjectMode::Staging, L"", std::move(file_observer), error, api);
        }, error, cleanup);
}
} // namespace chast
