#include "chast/control_cleanup_directory_borrow.h"
#include <openssl/sha.h>
#include <algorithm>
#include <atomic>
#include <mutex>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
bool fail(std::string* e, const char* s) { if (e) *e = s; return false; }
void number(Bytes& b, uint64_t v, unsigned width = 8) { for (unsigned n = 0; n != width; ++n) b.push_back(static_cast<uint8_t>(v >> (8 * n))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 2); b.insert(b.end(), s.begin(), s.end()); }
bool nonce(const std::string& s) { return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }); }
bool path_ok(const std::wstring& s) {
    if (s.empty() || s.size() > 14000 || !std::filesystem::path(s).is_absolute()) return false;
    for (size_t n = 0; n != s.size(); ++n) { const auto c = static_cast<uint32_t>(s[n]);
        if (!c || c > 0xffff || (c >= 0xdc00 && c <= 0xdfff)) return false;
        if (c >= 0xd800 && c <= 0xdbff && (++n == s.size() || s[n] < 0xdc00 || s[n] > 0xdfff)) return false; }
    return true;
}
void hash(Bytes& b, const Bytes& value) { std::array<uint8_t, 32> h{}; SHA256(value.data(), value.size(), h.data()); b.insert(b.end(), h.begin(), h.end()); }
bool prefix(const Bytes& b, const Bytes& expected) { return b.size() >= expected.size() && std::equal(expected.begin(), expected.end(), b.begin()); }
Bytes child_prefix(const DirectoryBorrowBinding& binding, uint64_t scope, const Bytes& encoded, bool barrier, bool named, bool sidecar = false) {
    Bytes b = binding.child.kind == DirectoryChildKind::File ? Bytes{'C','F','O','2'} : Bytes{'C','D','A','2'};
    if (sidecar) b[3] = '5'; else if (named) b[3] = '4'; else if (barrier) b[3] = '3'; number(b, scope); text(b, binding.child.object);
    if (named || sidecar) number(b, barrier, 1); else if (barrier) number(b, 1, 1);
    number(b, encoded.size(), 2); b.insert(b.end(), encoded.begin(), encoded.end()); return b;
}
constexpr size_t kPreparationHeaderBytes = 4 + 8 + 2 + 32;
}
bool encode_directory_borrow_binding(const DirectoryBorrowBinding& p, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (p.resource < 64 || p.parent_resource < 64 || p.child.resource < 64 || p.resource == p.parent_resource || p.resource == p.child.resource || p.parent_resource == p.child.resource ||
        !nonce(p.object) || !nonce(p.parent_object) || !nonce(p.child.object) || p.object == p.parent_object || p.object == p.child.object || p.parent_object == p.child.object ||
        (p.child.kind != DirectoryChildKind::Directory && p.child.kind != DirectoryChildKind::File) || !p.process.pid || !p.process.created ||
        p.process.sid.empty() || p.process.sid.size() > 512 || p.process.sid.find('\0') != std::string::npos || !path_ok(p.path) ||
        !p.root.handle || p.root.handle == UINT64_MAX || !p.root.identity.created || !(p.root.identity.attributes & 0x10) || (p.root.identity.attributes & 0x400) ||
        std::none_of(p.root.identity.file_id.begin(), p.root.identity.file_id.end(), [](auto c) { return c; }))
        return fail(error, "directory borrow lacks its distinct original parent/child/lease/process/handle identity");
    Bytes b{'C','L','N','1'}; number(b, p.resource); text(b, p.object); number(b, p.parent_resource); text(b, p.parent_object);
    number(b, p.child.resource); text(b, p.child.object); number(b, static_cast<uint8_t>(p.child.kind), 1);
    number(b, p.process.pid, 4); number(b, p.process.session, 4); number(b, p.process.created); text(b, p.process.sid);
    number(b, p.root.handle); number(b, p.root.identity.volume); b.insert(b.end(), p.root.identity.file_id.begin(), p.root.identity.file_id.end());
    number(b, p.root.identity.created); number(b, p.root.identity.attributes, 4); number(b, p.root.identity.links, 4);
    number(b, p.path.size(), 2); for (auto c : p.path) number(b, static_cast<uint16_t>(c), 2); out.swap(b); return true;
}
struct ControlCleanupDirectoryBorrowJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    ControlCleanupResourceKind kind;
    uint64_t resource = 0, parent_resource = 0;
    std::string object, parent_object;
    DirectoryChildRef child;
    DirectoryBorrowBinding binding;
    Bytes encoded, preparation;
    bool attempted = false;
    std::atomic<bool> done{false};
    mutable std::mutex mutex;
    bool complete_locked() {
        if (done) return true; std::string error;
        if (journal->requires_reopen() && !journal->reconcile(&error)) return false;
        const auto sessions = journal->sessions(); const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context; });
        if (s == sessions.end()) return false;
        const auto owned = std::find_if(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; });
        const auto actual = std::find_if(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == child.resource; });
        const bool unused = actual == s->resources.end();
        if (!unused) {
            Bytes terminal = child.kind == DirectoryChildKind::File ? Bytes{'C','F','E','2'} : Bytes{'C','D','E','2'}; text(terminal, child.object);
            const bool named = child.kind == DirectoryChildKind::Directory && actual->prepared.size() > kPreparationHeaderBytes && actual->prepared[3] == '4';
            const bool receive = child.kind == DirectoryChildKind::File && actual->prepared.size() > kPreparationHeaderBytes && actual->prepared[3] == '4';
            const bool sidecar = child.kind == DirectoryChildKind::File && actual->prepared.size() > kPreparationHeaderBytes && actual->prepared[3] == '5';
            const bool barrier = actual->prepared.size() >= 4 && (actual->prepared[3] == '3' || receive || sidecar || (named && actual->prepared[kPreparationHeaderBytes] == 1));
            if (sidecar) terminal[3] = '5'; else if (named || receive) terminal[3] = '4'; else if (barrier) terminal[3] = '3';
            if (!attempted || actual->kind != kind || actual->disposition != ControlCleanupDisposition::Verified || actual->effect_pending ||
                !prefix(actual->prepared, child_prefix(binding, 16 + static_cast<uint8_t>(kind), encoded, barrier, named || receive, sidecar)) || !prefix(actual->retirement_evidence, terminal)) return false;
        }
        if (owned == s->resources.end()) { if (!unused) return false; done = true; return true; }
        if (!attempted || owned->kind != kind || owned->prepared != preparation || owned->effect_sequence || owned->effect_pending || owned->disposition == ControlCleanupDisposition::Abandoned) return false;
        Bytes proof{'C','L','T','1'}; hash(proof, encoded); number(proof, unused, 1);
        hash(proof, unused ? Bytes{} : actual->prepared); hash(proof, unused ? Bytes{} : actual->retirement_evidence);
        if (owned->disposition == ControlCleanupDisposition::Verified) { if (owned->retirement_evidence != proof) return false; }
        else {
            if (owned->disposition == ControlCleanupDisposition::Open && !journal->retire(context.session_id, resource, &error)) return false;
            if (!journal->verify(context.session_id, resource, proof, &error)) return false;
        }
        done = true; return true;
    }
};
ControlCleanupDirectoryBorrowJournal::ControlCleanupDirectoryBorrowJournal(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
ControlCleanupDirectoryBorrowJournal::~ControlCleanupDirectoryBorrowJournal() = default;
std::shared_ptr<ControlCleanupDirectoryBorrowJournal> ControlCleanupDirectoryBorrowJournal::allocate(std::shared_ptr<ControlCleanupJournal> journal,
    const ControlCleanupContext& context, uint64_t resource, ControlCleanupResourceKind kind, uint64_t parent_resource,
    const std::string& parent_object, DirectoryChildRef child, std::string* error) {
    if (error) error->clear();
    if (!journal || resource < 64 || parent_resource < 64 || child.resource < 64 || resource == parent_resource || resource == child.resource || parent_resource == child.resource ||
        !nonce(parent_object) || !nonce(child.object) || parent_object == child.object || (child.kind != DirectoryChildKind::File && child.kind != DirectoryChildKind::Directory) ||
        (kind != ControlCleanupResourceKind::ClipboardStaging && kind != ControlCleanupResourceKind::FileReceive && kind != ControlCleanupResourceKind::FileSource)) {
        fail(error, "directory child lease lacks its original scope and distinct parent/child"); return {};
    }
    const auto sessions = journal->sessions(); const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context && !s.ended; });
    if (s == sessions.end()) { fail(error, "directory child lease has no original session"); return {}; }
    const auto parent = std::find_if(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == parent_resource; });
    Bytes expected{'C','D','A','1'}; number(expected, 16 + static_cast<uint8_t>(kind)); text(expected, parent_object);
    bool parent_matches = parent != s->resources.end() && parent->kind == kind && prefix(parent->prepared, expected);
    expected[3] = '2'; parent_matches = parent_matches || (parent != s->resources.end() && parent->kind == kind && prefix(parent->prepared, expected));
    expected[3] = '3'; parent_matches = parent_matches || (parent != s->resources.end() && parent->kind == kind && prefix(parent->prepared, expected));
    expected[3] = '4'; parent_matches = parent_matches || (parent != s->resources.end() && parent->kind == kind && prefix(parent->prepared, expected));
    if (!parent_matches || parent->disposition != ControlCleanupDisposition::Open ||
        std::any_of(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; })) { fail(error, "directory child lease cannot replace or adopt a parent"); return {}; }
    auto p = std::make_unique<Impl>(); p->journal = std::move(journal); p->context = context; p->kind = kind; p->resource = resource;
    p->parent_resource = parent_resource; p->parent_object = parent_object; p->child = std::move(child); p->object = generate_control_cleanup_id();
    if (!nonce(p->object)) { fail(error, "directory child lease nonce unavailable"); return {}; }
    return std::shared_ptr<ControlCleanupDirectoryBorrowJournal>(new ControlCleanupDirectoryBorrowJournal(std::move(p)));
}
bool ControlCleanupDirectoryBorrowJournal::prepare(const DirectoryBorrowBinding& b) {
    std::lock_guard lock(impl_->mutex); std::string error; Bytes encoded;
    if (impl_->attempted || impl_->done || b.resource != impl_->resource || b.object != impl_->object || b.parent_resource != impl_->parent_resource ||
        b.parent_object != impl_->parent_object || b.child != impl_->child ||
        b.process != DirectoryProcess{impl_->context.process_id, impl_->context.os_session_id, impl_->context.process_created, impl_->context.store.owner_sid} ||
        !encode_directory_borrow_binding(b, encoded, &error)) return false;
    impl_->attempted = true; impl_->binding = b; impl_->encoded = std::move(encoded); impl_->preparation = {'C','L','P','1'};
    number(impl_->preparation, impl_->encoded.size(), 2); impl_->preparation.insert(impl_->preparation.end(), impl_->encoded.begin(), impl_->encoded.end());
    return impl_->journal->prepare_with_cleanup(impl_->context.session_id, impl_->resource, impl_->kind, impl_->preparation, 8, &error);
}
bool ControlCleanupDirectoryBorrowJournal::complete(const DirectoryBorrowBinding& b) {
    std::lock_guard lock(impl_->mutex);
    return (impl_->attempted ? b == impl_->binding : b.resource == impl_->resource && b.object == impl_->object && b.parent_resource == impl_->parent_resource &&
        b.parent_object == impl_->parent_object && b.child == impl_->child && b.process == DirectoryProcess{impl_->context.process_id, impl_->context.os_session_id, impl_->context.process_created, impl_->context.store.owner_sid}) && impl_->complete_locked();
}
bool ControlCleanupDirectoryBorrowJournal::retire_unused() { std::lock_guard lock(impl_->mutex); return impl_->complete_locked(); }
bool ControlCleanupDirectoryBorrowJournal::verified() const { return impl_->done.load(); }
uint64_t ControlCleanupDirectoryBorrowJournal::resource_id() const { return impl_->resource; }
const std::string& ControlCleanupDirectoryBorrowJournal::object_id() const { return impl_->object; }
}
