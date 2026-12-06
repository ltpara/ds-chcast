#include "chast/control_cleanup_file.h"
#include "chast/control_cleanup_directory_borrow.h"
#include "chast/control_cleanup_barrier.h"
#include "chast/control_cleanup_receive.h"
#include "chast/control_cleanup_source.h"
#include "chast/control_cleanup_receive_recovery.h"
#include "chast/control_cleanup_receive_resume.h"
#include "chast/host_security.h"
#include <openssl/sha.h>
#include <algorithm>
#include <cwchar>
#include <mutex>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
bool fail(std::string* e, const char* s) { if (e) *e = s; return false; }
void number(Bytes& b, uint64_t v, unsigned width = 8) { for (unsigned n = 0; n != width; ++n) b.push_back(static_cast<uint8_t>(v >> (8 * n))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 2); b.insert(b.end(), s.begin(), s.end()); }
void hash(Bytes& b, const Bytes& input) { std::array<uint8_t, 32> h{}; SHA256(input.data(), input.size(), h.data()); b.insert(b.end(), h.begin(), h.end()); }
void path(Bytes& b, const std::wstring& s) { number(b, s.size(), 2); for (auto c : s) number(b, static_cast<uint16_t>(c), 2); }
bool nonce(const std::string& s) { return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }); }
bool path_ok(const std::wstring& s, size_t limit = 14000) {
    if (s.empty() || s.size() > limit) return false;
    for (size_t n = 0; n != s.size(); ++n) { const auto c = static_cast<uint32_t>(s[n]);
        if (!c || c > 0xffff || (c >= 0xdc00 && c <= 0xdfff)) return false;
        if (c >= 0xd800 && c <= 0xdbff && (++n == s.size() || s[n] < 0xdc00 || s[n] > 0xdfff)) return false; }
    return true;
}
bool mode_ok(FileObjectMode m) { return writable_file_object(m) || m == FileObjectMode::Source; }
bool kind_ok(ControlCleanupResourceKind k, FileObjectMode m) {
    return m == FileObjectMode::Resume ? k == ControlCleanupResourceKind::FileReceive : m == FileObjectMode::Source ? k == ControlCleanupResourceKind::FileSource :
        (m == FileObjectMode::Staging ? k == ControlCleanupResourceKind::ClipboardStaging : m == FileObjectMode::Temporary &&
            (k == ControlCleanupResourceKind::ClipboardStaging || k == ControlCleanupResourceKind::FileReceive));
}
bool handle_ok(uint64_t h) { return h && h != UINT64_MAX; }
bool nt_ok(uint32_t v) { return static_cast<int32_t>(v) >= 0 && v != 0x103; }
bool api_ok(FileObjectApi a) { return a >= FileObjectApi::Open && a <= FileObjectApi::Truncate; }
bool plain(const FileObjectIdentity& i, bool directory, FileObjectMode mode = FileObjectMode::Source) {
    return i.created && std::any_of(i.file_id.begin(), i.file_id.end(), [](auto b) { return b; }) && !(i.attributes & 0x400) &&
        (directory ? (i.attributes & 0x10) != 0 : !(i.attributes & 0x10) && i.links && (mode == FileObjectMode::Source || mode == FileObjectMode::Resume || i.links == 1));
}
void identity(Bytes& b, const FileObjectIdentity& i) { number(b, i.volume); b.insert(b.end(), i.file_id.begin(), i.file_id.end()); number(b, i.created); number(b, i.attributes, 4); number(b, i.links, 4); }
Bytes proof(const FileObjectCleanupStatus& s) {
    Bytes b{'C', 'F', 'E', '1'}; text(b, s.object_id); number(b, s.sequence); number(b, static_cast<uint8_t>(s.mode), 1);
    number(b, s.opened, 1); number(b, s.position_known, 1); number(b, s.position); number(b, s.data_flushed, 1); number(b, s.published, 1);
    number(b, s.publication_uncertain, 1); number(b, s.publication_observed, 1); path(b, s.publication_attempted_leaf); path(b, s.published_leaf); identity(b, s.identity); return b;
}
}
bool encode_control_cleanup_file_preparation(const FileObjectPreparation& p, ControlCleanupResourceKind kind, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!mode_ok(p.mode) || !kind_ok(kind, p.mode) || !nonce(p.object_id) || !p.process.pid || !p.process.created || p.process.sid.empty() ||
        p.process.sid.size() > 512 || p.process.sid.find('\0') != std::string::npos || !path_ok(p.parent) ||
        !std::filesystem::path(p.parent).is_absolute() || !valid_file_object_leaf(p.leaf) || (p.borrowed_parent ? !p.anchors.empty() : p.anchors.empty()) || p.anchors.size() > 64 ||
        (temporary_file_object(p.mode) && p.leaf != L"chast-file-" + std::wstring(p.object_id.begin(), p.object_id.end())) ||
        (p.mode == FileObjectMode::Staging && (!p.borrowed_parent || !p.cleanup_barrier)) ||
        (p.cleanup_barrier && (!valid_cleanup_barrier_ref(*p.cleanup_barrier) || p.cleanup_barrier->object == p.object_id ||
            (p.borrowed_parent && (p.cleanup_barrier->resource == p.borrowed_parent->child.resource || p.cleanup_barrier->resource == p.borrowed_parent->parent_resource || p.cleanup_barrier->resource == p.borrowed_parent->resource)))))
        return fail(error, "file preparation lacks its original process/parent/leaf/mode");
    Bytes b{'C', 'F', 'O', '1'}; number(b, 16 + static_cast<uint8_t>(kind)); text(b, p.object_id);
    if (p.cleanup_barrier) { b[3] = '3'; number(b, bool(p.borrowed_parent), 1); }
    if (p.borrowed_parent) {
        Bytes binding; const auto& borrowed = *p.borrowed_parent;
        if (borrowed.child.object != p.object_id || borrowed.child.kind != DirectoryChildKind::File || borrowed.process != p.process || borrowed.path != p.parent ||
            !encode_directory_borrow_binding(borrowed, binding, error)) return fail(error, "file preparation has a foreign original parent binding");
        if (!p.cleanup_barrier) b[3] = '2'; number(b, binding.size(), 2); b.insert(b.end(), binding.begin(), binding.end());
    }
    if (p.cleanup_barrier) { number(b, p.cleanup_barrier->resource); text(b, p.cleanup_barrier->object); }
    number(b, static_cast<uint8_t>(p.mode), 1);
    number(b, p.process.pid, 4); number(b, p.process.session, 4); number(b, p.process.created); text(b, p.process.sid); path(b, p.parent); path(b, p.leaf); number(b, p.anchors.size(), 1);
    for (size_t n = 0; n != p.anchors.size(); ++n) { const auto& a = p.anchors[n];
        if (!handle_ok(a.handle) || !plain(a.identity, true) || std::any_of(p.anchors.begin(), p.anchors.begin() + n, [&](const auto& other) { return other.handle == a.handle; }))
            return fail(error, "file preparation has invalid or duplicate original directory anchors");
        number(b, a.handle); identity(b, a.identity); }
    if (p.receive_binding) {
        Bytes binding; const auto& receive = *p.receive_binding;
        if (p.mode != FileObjectMode::Staging || !p.borrowed_parent || !p.cleanup_barrier || receive.file_object != p.object_id ||
            receive.file_resource != p.borrowed_parent->child.resource || receive.barrier != *p.cleanup_barrier ||
            receive.resource == p.borrowed_parent->resource || receive.resource == p.borrowed_parent->parent_resource ||
            !encode_file_receive_binding(receive, binding, error)) return fail(error, "file preparation has a foreign original receiver/offer");
        b[3] = '4'; number(b, binding.size(), 2); b.insert(b.end(), binding.begin(), binding.end());
    }
    if (p.sidecar_binding) {
        const auto& sidecar = *p.sidecar_binding; Bytes binding;
        if (p.receive_binding || p.mode != FileObjectMode::Staging || !p.borrowed_parent || !p.cleanup_barrier || sidecar.receive.barrier != *p.cleanup_barrier ||
            sidecar.receive.file_resource == p.borrowed_parent->child.resource || sidecar.receive.resource == p.borrowed_parent->child.resource ||
            sidecar.receive.file_object == p.object_id || sidecar.receive.object == p.object_id || !encode_file_receive_sidecar(sidecar, binding, error))
            return fail(error, "sidecar preparation has a foreign original payload or metadata binding");
        b[3] = '5'; number(b, binding.size(), 2); b.insert(b.end(), binding.begin(), binding.end());
    }
    if (p.source_binding) {
        Bytes binding; const auto& source = *p.source_binding;
        if (p.mode != FileObjectMode::Source || p.receive_binding || p.sidecar_binding || !p.cleanup_barrier ||
            source.file_object != p.object_id || source.barrier != *p.cleanup_barrier || source.access.thread.process != p.process ||
            (p.borrowed_parent && source.file_resource != p.borrowed_parent->child.resource) || !encode_file_source_binding(source, binding, error))
            return fail(error, "source preparation has a foreign original reader/access/call binding");
        Bytes wrapper{'C','F','O','6'}; number(wrapper, b.size(), 4); wrapper.insert(wrapper.end(), b.begin(), b.end());
        number(wrapper, binding.size(), 2); wrapper.insert(wrapper.end(), binding.begin(), binding.end()); b.swap(wrapper);
    }
    if (b.size() > 32768) return fail(error, "file preparation exceeds its durable payload limit"); out.swap(b); return true;
}
bool encode_control_cleanup_file_intent(const FileObjectIntent& i, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!nonce(i.object_id) || !i.sequence || !api_ok(i.api) || (i.api == FileObjectApi::Probe ? i.handle != 0 : !handle_ok(i.handle)) ||
        i.anchor >= 64 || (i.api != FileObjectApi::CloseAnchor && i.anchor) || i.offset > INT64_MAX ||
        ((i.api == FileObjectApi::Read || i.api == FileObjectApi::Write) ? !i.requested || i.requested > kFileObjectChunk || i.offset > static_cast<uint64_t>(INT64_MAX) - i.requested :
          i.api == FileObjectApi::QueryName ? i.requested != kFileObjectNameCapacity : i.requested != 0) ||
        (i.api != FileObjectApi::Read && i.api != FileObjectApi::Write && i.api != FileObjectApi::Seek && i.api != FileObjectApi::Truncate && i.offset) ||
        (i.api == FileObjectApi::Publish ? !valid_file_object_leaf(i.leaf) : !i.leaf.empty() || i.replace) ||
        (i.api != FileObjectApi::Write && i.digest != std::array<uint8_t, 32>{}) ||
        ((i.api == FileObjectApi::Open || i.api == FileObjectApi::Read || i.api == FileObjectApi::Write || i.api == FileObjectApi::Seek ||
          i.api == FileObjectApi::Flush || i.api == FileObjectApi::Publish || i.api == FileObjectApi::Truncate) ? i.cleanup : i.api != FileObjectApi::QueryIdentity && i.api != FileObjectApi::QueryName && !i.cleanup))
        return fail(error, "file intent has no exact admitted original API/range/handle");
    Bytes b{'C', 'F', 'I', '1'}; text(b, i.object_id); number(b, i.sequence); number(b, static_cast<uint8_t>(i.api), 1);
    number(b, i.handle); number(b, i.anchor, 4); number(b, i.cleanup, 1); number(b, i.offset); number(b, i.requested, 4);
    number(b, i.replace, 1); path(b, i.leaf); b.insert(b.end(), i.digest.begin(), i.digest.end()); out.swap(b); return true;
}
bool encode_control_cleanup_file_result(const FileObjectResult& r, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!r.sequence || !api_ok(r.api)) return fail(error, "file result has no original sequence/API");
    const unsigned expected = r.api == FileObjectApi::QueryIdentity ? 7 : r.api == FileObjectApi::Read || r.api == FileObjectApi::Truncate ? 3 : r.api == FileObjectApi::Probe && r.values[0] ? 31 : 1;
    if (r.executed != expected || (r.api == FileObjectApi::Probe ? (r.values[0] ? !handle_ok(r.handle) : r.handle != 0) :
        r.api != FileObjectApi::Open && !handle_ok(r.handle)) || (r.api != FileObjectApi::Open && r.api != FileObjectApi::Publish && (r.information || r.io_status)) ||
        ((r.api != FileObjectApi::Read && r.api != FileObjectApi::Write) && r.transferred) || r.transferred > kFileObjectChunk ||
        (r.api != FileObjectApi::Seek && r.position) || r.position > INT64_MAX ||
        (r.api != FileObjectApi::Read && r.digest != std::array<uint8_t, 32>{}) ||
        (r.api == FileObjectApi::Read && !r.values[1] && r.digest != std::array<uint8_t, 32>{}))
        return fail(error, "file result fabricates outputs or loses its exact executed API group");
    if (r.api == FileObjectApi::QueryName ?
        ((r.values[0] && r.values[0] < kFileObjectNameCapacity) ? r.name.size() != r.values[0] || !path_ok(r.name, kFileObjectNameCapacity - 1) : !r.name.empty()) : !r.name.empty())
        return fail(error, "file name result does not preserve its exact bounded original DWORD/string");
    for (unsigned n = 0; n != 5; ++n) {
        if (!(r.executed & (1u << n)) && (r.values[n] || r.errors[n])) return fail(error, "unexecuted file result field is nonempty");
        if ((r.executed & (1u << n)) && ((r.api == FileObjectApi::Open || r.api == FileObjectApi::Publish) ? static_cast<int32_t>(r.values[n]) >= 0 : r.values[n] != 0) && r.errors[n])
            return fail(error, "successful original file return has a fabricated failure error");
    }
    if (r.api == FileObjectApi::Truncate && (r.identity != FileObjectIdentity{} || r.length > INT64_MAX || (!r.values[1] && r.length)))
        return fail(error, "truncate result fabricates identity or loses its actual length query");
    if (r.api != FileObjectApi::QueryIdentity && r.api != FileObjectApi::Probe && r.api != FileObjectApi::Truncate && (r.identity != FileObjectIdentity{} || r.length))
        return fail(error, "non-query original file result has fabricated identity/length");
    const auto at = r.api == FileObjectApi::Probe ? 1u : 0u;
    if ((r.api == FileObjectApi::QueryIdentity || r.api == FileObjectApi::Probe) &&
        ((!r.values[at] && (r.identity.volume || r.identity.file_id != std::array<uint8_t, 16>{})) ||
         (!r.values[at + 1] && (r.identity.created || r.identity.attributes || r.identity.links)) ||
         (!r.values[at + 2] && r.length))) return fail(error, "failed original file query has fabricated output");
    Bytes b{'C', 'F', 'R', '1'}; number(b, r.sequence); number(b, static_cast<uint8_t>(r.api), 1); number(b, r.executed, 1); number(b, r.handle);
    number(b, r.information); number(b, r.io_status, 4); number(b, r.transferred, 4); number(b, r.position); number(b, r.length);
    for (unsigned n = 0; n != 5; ++n) { number(b, r.values[n], 4); number(b, r.errors[n], 4); }
    identity(b, r.identity); b.insert(b.end(), r.digest.begin(), r.digest.end()); path(b, r.name);
    if (b.size() > 32768) return fail(error, "original file result exceeds its durable payload limit"); out.swap(b); return true;
}
struct ControlCleanupFileJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    ControlCleanupResourceKind kind = ControlCleanupResourceKind::FileReceive;
    FileObjectMode mode = FileObjectMode::Temporary;
    uint64_t resource = 0, sequence = 0, file = 0, probe = 0, position = 0;
    std::string object;
    std::wstring published_leaf, publication_attempted_leaf;
    FileObjectPreparation origin;
    FileObjectIntent last;
    FileObjectIdentity original;
    Bytes preparation, intent, result;
    std::vector<bool> anchors_closed;
    std::shared_ptr<IOriginalDirectoryBorrow> borrow;
    std::shared_ptr<ControlCleanupDirectoryBorrowJournal> borrow_plan;
    std::shared_ptr<ControlCleanupBarrierJournal> barrier;
    std::shared_ptr<ControlCleanupReceiveJournal> receive;
    std::shared_ptr<ControlCleanupSourceJournal> source;
    std::shared_ptr<ControlCleanupReceiveRecoveryClaim> recovery;
    std::shared_ptr<ControlCleanupReceiveResumeClaim> resume;
    bool resume_prefix = false, resume_truncated = false, resume_publication = false;
    std::shared_ptr<HostSecurity> recovery_security;
    std::function<int64_t()> recovery_clock;
    std::shared_ptr<detail::ReceiveResumeRevocation> resume_revocation;
    bool recovery_sidecar = false;
    std::optional<FileAccessScopeUse> source_access;
    FileObjectResult original_result;
    uint64_t original_length = 0;
    std::optional<FileReceiveSidecarBinding> sidecar;
    Bytes sidecar_bytes;
    bool sidecar_written = false;
    uint64_t sidecar_flush_sequence = 0;
    bool bound = false, attempted = false, prepared_ack = false, cleanup_prepared = false;
    bool retiring = false, pending = false, authorized = false, veto = false, fatal = false, verified = false;
    bool open_known = true, opened = false, identity_known = false, position_known = true, flushed = false, published = false, deleted = false, resolved = false, open_failed = false;
    bool publication_uncertain = false, publication_observed = false;
    mutable std::mutex mutex;
    uint64_t parent_handle() const { return origin.borrowed_parent ? origin.borrowed_parent->root.handle : origin.anchors.back().handle; }
    Bytes terminal_proof(const FileObjectCleanupStatus& s) const {
        auto b = proof(s); if (borrow) { b[3] = '2'; Bytes encoded; std::array<uint8_t, 32> hash{}; encode_directory_borrow_binding(borrow->binding(), encoded, nullptr);
            SHA256(encoded.data(), encoded.size(), hash.data()); b.insert(b.end(), hash.begin(), hash.end()); }
        if (barrier) { b[3] = '3'; number(b, bool(borrow), 1); const auto ref = barrier->reference(); number(b, ref.resource); text(b, ref.object);
            const auto evidence = barrier->evidence(); std::array<uint8_t, 32> hash{}; SHA256(evidence.data(), evidence.size(), hash.data()); b.insert(b.end(), hash.begin(), hash.end()); }
        if (receive) { Bytes data{'C','F','E', static_cast<uint8_t>(sidecar ? '5' : '4')}; text(data, object); number(data, b.size(), 4); data.insert(data.end(), b.begin(), b.end());
            hash_preparation(data); b.swap(data); }
        if (source) { Bytes data{'C','F','E','6'}; text(data, object); number(data, b.size(), 4); data.insert(data.end(), b.begin(), b.end());
            hash_preparation(data); hash(data, source->evidence()); b.swap(data); }
        if (recovery) { Bytes data{'C','F','E','7'}; text(data, object); number(data, b.size(), 4); data.insert(data.end(), b.begin(), b.end());
            hash_preparation(data); hash(data, recovery->evidence()); number(data, recovery_sidecar, 1); b.swap(data); }
        if (resume) { Bytes data{'C','F','E','8'}; text(data, object); number(data, b.size(), 4); data.insert(data.end(), b.begin(), b.end());
            hash_preparation(data); hash(data, resume->evidence()); number(data, recovery_sidecar, 1); b.swap(data); } return b;
    }
    void hash_preparation(Bytes& out) const { std::array<uint8_t, 32> hash{}; SHA256(preparation.data(), preparation.size(), hash.data()); out.insert(out.end(), hash.begin(), hash.end()); }
    bool snapshot(ControlCleanupResource& out, bool& exists, std::string* error) {
        exists = false; if (journal->requires_reopen() && !journal->reconcile(error)) return false;
        const auto sessions = journal->sessions(); const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context; });
        if (s == sessions.end()) return fail(error, "original file session context disappeared");
        const auto r = std::find_if(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; });
        if (r == s->resources.end()) return true;
        if (r->kind != kind || r->prepared != preparation) return fail(error, "original file preparation was replaced"); out = *r; exists = true; return true;
    }
    bool retire(std::string* error) {
        ControlCleanupResource r; bool exists; if (!snapshot(r, exists, error)) return false;
        if (!exists) { if (sequence || prepared_ack) return fail(error, "original file preparation disappeared"); retiring = true; if (!bound) verified = true; return true; }
        if (r.disposition == ControlCleanupDisposition::Abandoned) return fail(error, "abandoned file cannot become verified");
        if (r.disposition == ControlCleanupDisposition::Open && !journal->retire(context.session_id, resource, error)) return false;
        retiring = cleanup_prepared = true; return true;
    }
    bool next(const FileObjectIntent& i) const {
        if (!bound || !(i.cleanup ? cleanup_prepared : prepared_ack) || pending || fatal || verified || i.object_id != object || sequence == UINT64_MAX || i.sequence != sequence + 1) return false;
        if (publication_uncertain && i.api != FileObjectApi::QueryName) return false;
        if (i.cleanup && barrier && !barrier->verified()) return false;
        if (i.cleanup && receive && !receive->verified()) return false;
        if (i.cleanup && source && !source->verified()) return false;
        switch (i.api) {
        case FileObjectApi::Open: return !sequence && !opened && i.handle == parent_handle();
        case FileObjectApi::QueryIdentity: return opened && file && !deleted && i.handle == file;
        case FileObjectApi::Read: case FileObjectApi::Seek: return opened && file && identity_known && position_known && !published && !deleted && i.handle == file && (i.api == FileObjectApi::Seek || i.offset == position);
        case FileObjectApi::Write: return writable_file_object(mode) && opened && file && identity_known && position_known && !published && !deleted && i.handle == file && i.offset == position;
        case FileObjectApi::Flush: return writable_file_object(mode) && opened && file && identity_known && !published && !deleted && i.handle == file;
        case FileObjectApi::Truncate: return mode == FileObjectMode::Resume && resume && resume_prefix && !resume_truncated && opened && file && identity_known && position_known &&
            i.handle == file && i.offset == position && position == resume->checkpoint_offset();
        case FileObjectApi::Publish: return writable_file_object(mode) && opened && file && identity_known && flushed && !published && !deleted && i.handle == file &&
            ((mode != FileObjectMode::Staging && mode != FileObjectMode::Resume) || !i.replace) && _wcsicmp(i.leaf.c_str(), origin.leaf.c_str()) != 0 &&
            (mode != FileObjectMode::Resume || (resume && resume_publication && position_known && position == resume->offer().size && i.leaf == resume->offer().final_leaf));
        case FileObjectApi::QueryName: return writable_file_object(mode) && opened && file && identity_known && publication_uncertain && !published && !deleted && i.handle == file;
        case FileObjectApi::Delete: return temporary_file_object(mode) && opened && identity_known && (!published || mode == FileObjectMode::Staging) && !deleted && file && i.handle == file;
        case FileObjectApi::Close: return file && i.handle == file && (mode == FileObjectMode::Source || mode == FileObjectMode::Resume || (mode == FileObjectMode::Temporary && published) || deleted);
        case FileObjectApi::Probe: return !file && !probe && !resolved && (deleted || (open_failed && !open_known));
        case FileObjectApi::CloseProbe: return probe && i.handle == probe;
        case FileObjectApi::CloseAnchor: return (!opened || mode == FileObjectMode::Source || mode == FileObjectMode::Resume || (mode == FileObjectMode::Temporary && published) || resolved) && !file && !probe &&
            i.anchor < origin.anchors.size() && !anchors_closed[i.anchor] && i.handle == origin.anchors[i.anchor].handle;
        }
        return false;
    }
    void observe(const FileObjectResult& r) {
        switch (last.api) {
        case FileObjectApi::Open:
            if (!nt_ok(r.values[0]) && !r.handle) { open_failed = true; open_known = !temporary_file_object(mode) || r.values[0] == 0xc0000035u; }
            else if (nt_ok(r.values[0]) && nt_ok(r.io_status) && r.information == (temporary_file_object(mode) ? 2u : 1u) && handle_ok(r.handle) &&
                (!origin.borrowed_parent || r.handle != origin.borrowed_parent->root.handle) &&
                std::none_of(origin.anchors.begin(), origin.anchors.end(), [&](const auto& a) { return a.handle == r.handle; })) { file = r.handle; opened = open_known = true; }
            else fatal = true; break;
        case FileObjectApi::QueryIdentity:
            if (r.values[0] && r.values[1] && r.values[2] && r.length <= INT64_MAX && plain(r.identity, false, mode)) {
                if (identity_known && !original.same_object(r.identity)) fatal = true; else { original = r.identity; original_length = r.length; identity_known = true; } } break;
        case FileObjectApi::Read: case FileObjectApi::Write:
            if (last.api == FileObjectApi::Write) flushed = false;
            if (r.transferred > last.requested || position > static_cast<uint64_t>(INT64_MAX) - r.transferred) fatal = true;
            else if (r.values[0]) { position += r.transferred; if (sidecar && last.api == FileObjectApi::Write && r.transferred == sidecar_bytes.size()) sidecar_written = true; }
            else position_known = false; break;
        case FileObjectApi::Seek: if (r.values[0]) { position = r.position; position_known = true; if (r.position != last.offset) fatal = true; } else position_known = false; break;
        case FileObjectApi::Flush: flushed = r.values[0] != 0; if (sidecar && flushed) sidecar_flush_sequence = r.sequence; break;
        case FileObjectApi::Truncate:
            if (r.values[0]) flushed = false;
            if (r.values[1]) original_length = r.length;
            resume_truncated = r.values[0] && r.values[1] && r.length == last.offset; break;
        case FileObjectApi::Publish:
            publication_attempted_leaf = last.leaf;
            if (r.values[0] == 0x103) fatal = true;
            else if (nt_ok(r.values[0]) && nt_ok(r.io_status)) { published = true; published_leaf = last.leaf; }
            else publication_uncertain = true; break;
        case FileObjectApi::QueryName:
            if (r.values[0] && r.values[0] < kFileObjectNameCapacity) {
                const auto where = file_object_name_disposition(origin, publication_attempted_leaf, r.name);
                if (where == FileObjectNameDisposition::Temporary) publication_uncertain = false;
                else if (where == FileObjectNameDisposition::Published) {
                    publication_uncertain = false; publication_observed = published = true; published_leaf = publication_attempted_leaf;
                }
            } break;
        case FileObjectApi::Delete: if (r.values[0]) deleted = true; break;
        case FileObjectApi::Close: if (r.values[0]) file = 0; break;
        case FileObjectApi::CloseProbe: if (r.values[0]) probe = 0; break;
        case FileObjectApi::CloseAnchor: if (r.values[0]) anchors_closed[last.anchor] = true; break;
        case FileObjectApi::Probe:
            if (!r.values[0]) { resolved = r.errors[0] == 2 || r.errors[0] == 3; if (open_failed && !opened && resolved) open_known = true; }
            else { probe = r.values[4] ? 0 : r.handle; resolved = opened && r.values[1] && r.values[2] && !original.same_object(r.identity); } break;
        }
    }
};
ControlCleanupFileJournal::ControlCleanupFileJournal(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
ControlCleanupFileJournal::~ControlCleanupFileJournal() = default;
std::shared_ptr<ControlCleanupFileJournal> ControlCleanupFileJournal::allocate(std::shared_ptr<ControlCleanupJournal> journal,
    const ControlCleanupContext& context, uint64_t resource, ControlCleanupResourceKind kind, FileObjectMode mode, std::string* error) {
    if (error) error->clear();
    if (!journal || resource < 64 || !mode_ok(mode) || mode == FileObjectMode::Resume || !kind_ok(kind, mode)) { fail(error, "file object needs its original source/receive/staging scope"); return {}; }
    const auto sessions = journal->sessions(); const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context && !s.ended; });
    if (s == sessions.end() || std::any_of(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; }) ||
        std::none_of(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == 16 + static_cast<uint8_t>(kind) && r.kind == kind &&
            r.disposition == ControlCleanupDisposition::Open && r.effect_pending && r.effect_sequence == 1 && r.effect_intent == Bytes({'C', 'S', 'I', '1', static_cast<uint8_t>(kind)}); })) {
        fail(error, "file object has no live original application intent"); return {};
    }
    auto p = std::make_unique<Impl>(); p->journal = std::move(journal); p->context = context; p->resource = resource; p->kind = kind; p->mode = mode;
    p->object = generate_control_cleanup_id(); if (!nonce(p->object)) { fail(error, "file object nonce could not be generated"); return {}; }
    return std::shared_ptr<ControlCleanupFileJournal>(new ControlCleanupFileJournal(std::move(p)));
}
const std::string& ControlCleanupFileJournal::object_id() const { return impl_->object; }
std::shared_ptr<ControlCleanupFileJournal> ControlCleanupFileJournal::allocate_recovery_source(
    const std::shared_ptr<ControlCleanupReceiveRecoveryClaim>& claim, const std::shared_ptr<HostSecurity>& security,
    bool sidecar, std::function<int64_t()> clock, std::string* error) {
    if (error) error->clear();
    if (!claim || !security || !clock || !claim->current(*security, clock(), error)) return {};
    const auto resource = ControlCleanupReceiveRecoveryClaim::resource_id + (sidecar ? 2 : 1);
    const auto sessions = claim->journal()->sessions();
    const auto session = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == claim->owner() && !s.ended; });
    if (session == sessions.end() || std::any_of(session->resources.begin(), session->resources.end(), [resource](const auto& r) { return r.id == resource; })) {
        fail(error, "claimed recovery file identity was already used"); return {};
    }
    auto p = std::make_unique<Impl>(); p->journal = claim->journal(); p->context = claim->owner(); p->resource = resource;
    p->kind = ControlCleanupResourceKind::FileSource; p->mode = FileObjectMode::Source; p->recovery = claim; p->recovery_security = security;
    p->recovery_sidecar = sidecar; p->recovery_clock = std::move(clock); p->object = generate_control_cleanup_id();
    if (!nonce(p->object)) { fail(error, "recovery source nonce could not be generated"); return {}; }
    return std::shared_ptr<ControlCleanupFileJournal>(new ControlCleanupFileJournal(std::move(p)));
}
uint64_t ControlCleanupFileJournal::resource_id() const { return impl_->resource; }
std::shared_ptr<ControlCleanupFileJournal> ControlCleanupFileJournal::allocate_resume_file(
    const std::shared_ptr<ControlCleanupReceiveResumeClaim>& claim, const std::shared_ptr<HostSecurity>& security,
    bool sidecar, std::function<int64_t()> clock, const std::shared_ptr<detail::ReceiveResumeRevocation>& revocation, std::string* error) {
    if (error) error->clear();
    if (!claim || !security || !clock || !revocation || !revocation->admitted() || !claim->current(*security, clock(), error)) return {};
    const auto resource = claim->resource_id + (sidecar ? 2 : 1); const auto sessions = claim->journal()->sessions();
    const auto session = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == claim->owner() && !s.ended; });
    if (session == sessions.end() || std::any_of(session->resources.begin(), session->resources.end(), [resource](const auto& r) { return r.id == resource; })) {
        fail(error, "resumed file identity was already used"); return {};
    }
    auto p = std::make_unique<Impl>(); p->journal = claim->journal(); p->context = claim->owner(); p->resource = resource;
    p->kind = sidecar ? ControlCleanupResourceKind::FileSource : ControlCleanupResourceKind::FileReceive;
    p->mode = sidecar ? FileObjectMode::Source : FileObjectMode::Resume; p->resume = claim; p->recovery_security = security;
    p->recovery_sidecar = sidecar; p->recovery_clock = std::move(clock); p->resume_revocation = revocation; p->object = generate_control_cleanup_id();
    if (!nonce(p->object)) { fail(error, "resume file nonce could not be generated"); return {}; }
    return std::shared_ptr<ControlCleanupFileJournal>(new ControlCleanupFileJournal(std::move(p)));
}
bool ControlCleanupFileJournal::confirm_resume_prefix(uint64_t offset, const std::array<uint8_t, 32>& digest, std::string* error) {
    std::lock_guard lock(impl_->mutex); auto& p = *impl_;
    if (!p.resume || p.recovery_sidecar || p.pending || p.resume_prefix || !p.opened || !p.identity_known || !p.position_known || p.position != offset ||
        offset != p.resume->checkpoint_offset() || digest != p.resume->checkpoint_digest() ||
        p.original.links != 1 || !p.original.same_object(p.resume->history().payload_identity()) || !p.resume->current(*p.recovery_security, p.recovery_clock(), error))
        return fail(error, "resume prefix does not match this original writable handle and acknowledged checkpoint");
    p.resume_prefix = true; return true;
}
bool ControlCleanupFileJournal::resume_flush_evidence(uint64_t offset, uint64_t& sequence, Bytes& out, std::string* error) const {
    std::lock_guard lock(impl_->mutex); auto& p = *impl_;
    if (!p.resume || p.recovery_sidecar || !p.resume_truncated || p.pending || !p.flushed || !p.position_known || p.position != offset || p.original_length != offset || p.original.links != 1 ||
        p.last.api != FileObjectApi::Flush || p.result.empty() || !p.original_result.values[0] || p.original_result.sequence != p.sequence)
        return fail(error, "resume checkpoint has no exact confirmed original flush");
    ControlCleanupResource resource; bool exists;
    if (!p.snapshot(resource, exists, error) || !exists || resource.effect_pending || resource.effect_sequence != p.sequence ||
        resource.effect_intent != p.intent || resource.effect_result != p.result || resource.effect_not_submitted) return false;
    out = {'C','R','W','1'}; hash(out, p.resume->evidence()); hash(out, p.preparation); hash(out, p.intent); hash(out, p.result);
    number(out, p.sequence); number(out, offset); identity(out, p.original); sequence = p.sequence; return true;
}
bool ControlCleanupFileJournal::confirm_resume_publication(std::string* error) {
    std::lock_guard lock(impl_->mutex); auto& p = *impl_;
    if (!p.resume || p.recovery_sidecar || p.resume_publication || !p.resume_truncated || p.pending || !p.flushed || !p.position_known ||
        p.position != p.resume->offer().size || p.original_length != p.position || p.original.links != 1 || p.last.api != FileObjectApi::Flush ||
        !p.resume->current(*p.recovery_security, p.recovery_clock(), error)) return fail(error, "resume publication has no exact current file/digest/flush owner");
    p.resume_publication = true; return true;
}
bool ControlCleanupFileJournal::resume_publication_evidence(Bytes& out, std::string* error) const {
    std::lock_guard lock(impl_->mutex); auto& p = *impl_;
    if (!p.resume || p.recovery_sidecar || !p.resume_publication || p.pending || !p.published || p.publication_uncertain ||
        p.last.api != FileObjectApi::Publish || !nt_ok(p.original_result.values[0]) || !nt_ok(p.original_result.io_status) ||
        p.published_leaf != p.resume->offer().final_leaf || p.last.replace || p.result.empty())
        return fail(error, "resume publication has no durably confirmed exact original rename result");
    ControlCleanupResource resource; bool exists;
    if (!p.snapshot(resource, exists, error) || !exists || resource.effect_pending || resource.effect_sequence != p.sequence ||
        resource.effect_intent != p.intent || resource.effect_result != p.result || resource.effect_not_submitted) return false;
    out = {'C','R','N','1'}; hash(out, p.resume->evidence()); hash(out, p.preparation); hash(out, p.intent); hash(out, p.result);
    number(out, p.sequence); identity(out, p.original); path(out, p.published_leaf); return true;
}
bool ControlCleanupFileJournal::bind_original() { std::lock_guard lock(impl_->mutex); if (impl_->bound || impl_->retiring || impl_->verified ||
    (impl_->mode == FileObjectMode::Staging && !impl_->barrier) || (impl_->barrier && !impl_->barrier->ready_for({impl_->resource, impl_->object, CleanupBarrierMemberKind::File}))) return false; impl_->bound = true; return true; }
FileObjectObserver ControlCleanupFileJournal::observer() {
    FileObjectObserver o; o.object_id = impl_->object; const auto self = shared_from_this();
    if (impl_->barrier) o.cleanup_barrier = impl_->barrier->reference();
    if (impl_->receive && !impl_->sidecar) o.receive_binding = impl_->receive->binding();
    o.sidecar_binding = impl_->sidecar;
    if (impl_->source) { o.source_binding = impl_->source->binding(); o.source_access = impl_->source_access; }
    o.prepare_owner = [self](const auto& p) { return self->prepare_owner(p); }; o.prepare = [self](const auto& i) { return self->prepare(i); };
    o.not_submitted = [self](const auto& i) { return self->not_submitted(i); }; o.complete = [self](const auto& r) { return self->complete(r); };
    o.recover_cleanup = [self](uint64_t s) { return self->recover_cleanup(s); };
    if (impl_->recovery) o.ordinary_admitted = [self] {
        auto& p = *self->impl_; std::string error;
        return p.recovery->current(*p.recovery_security, p.recovery_clock(), &error);
    };
    if (impl_->resume) o.ordinary_admitted = [self] {
        auto& p = *self->impl_; std::string error;
        return p.resume_revocation->admitted() && p.resume->current(*p.recovery_security, p.recovery_clock(), &error);
    };
    return o;
}
bool ControlCleanupFileJournal::prepare_owner(const FileObjectPreparation& p) {
    std::lock_guard lock(impl_->mutex); std::string error; Bytes b;
    if (impl_->recovery) {
        const auto& h = impl_->recovery->history();
        const auto& parent = impl_->recovery_sidecar ? h.sidecar_parent() : h.payload_parent();
        const auto& leaf = impl_->recovery_sidecar ? h.sidecar_leaf() : h.payload_leaf();
        const auto& identity = impl_->recovery_sidecar ? h.sidecar_parent_identity() : h.payload_parent_identity();
        if (!impl_->recovery->current(*impl_->recovery_security, impl_->recovery_clock(), &error) || p.mode != FileObjectMode::Source ||
            p.parent != parent || p.leaf != leaf || p.anchors.empty() || !p.anchors.back().identity.same_object(identity)) return false;
    }
    if (impl_->resume) {
        const auto& h = impl_->resume->history(); const bool metadata = impl_->recovery_sidecar;
        if (!impl_->resume->current(*impl_->recovery_security, impl_->recovery_clock(), &error) ||
            p.parent != (metadata ? h.sidecar_parent() : h.payload_parent()) || p.leaf != (metadata ? h.sidecar_leaf() : h.payload_leaf()) ||
            p.anchors.empty() || !p.anchors.back().identity.same_object(metadata ? h.sidecar_parent_identity() : h.payload_parent_identity())) return false;
    }
    if (!impl_->bound || impl_->retiring || impl_->attempted || p.object_id != impl_->object || p.mode != impl_->mode ||
        p.receive_binding != (impl_->receive && !impl_->sidecar ? std::optional<FileReceiveBinding>(impl_->receive->binding()) : std::nullopt) || p.sidecar_binding != impl_->sidecar ||
        p.source_binding != (impl_->source ? std::optional<FileSourceBinding>(impl_->source->binding()) : std::nullopt) ||
        (impl_->source && (!impl_->source->creation_authorized() || !impl_->source_access || !impl_->source_access->ready())) ||
        (impl_->receive && !impl_->receive->creation_authorized()) ||
        p.process != DirectoryProcess{impl_->context.process_id, impl_->context.os_session_id, impl_->context.process_created, impl_->context.store.owner_sid} ||
        (p.borrowed_parent ? !impl_->borrow || !impl_->borrow->ready() || *p.borrowed_parent != impl_->borrow->binding() || p.borrowed_parent->child.resource != impl_->resource : bool(impl_->borrow_plan)) ||
        (p.cleanup_barrier != (impl_->barrier ? std::optional<CleanupBarrierRef>(impl_->barrier->reference()) : std::nullopt)) ||
        (impl_->barrier && !impl_->barrier->ready_for({impl_->resource, impl_->object, CleanupBarrierMemberKind::File})) ||
        !encode_control_cleanup_file_preparation(p, impl_->kind, b, &error)) return false;
    if (impl_->recovery) {
        Bytes linked{'C','F','O','7'}; number(linked, b.size(), 4); linked.insert(linked.end(), b.begin(), b.end());
        hash(linked, impl_->recovery->evidence()); number(linked, impl_->recovery_sidecar, 1); b.swap(linked);
    }
    if (impl_->resume) {
        Bytes linked{'C','F','O','8'}; number(linked, b.size(), 4); linked.insert(linked.end(), b.begin(), b.end());
        hash(linked, impl_->resume->evidence()); number(linked, impl_->recovery_sidecar, 1); b.swap(linked);
    }
    impl_->origin = p; impl_->preparation = std::move(b); impl_->attempted = true; impl_->anchors_closed.assign(p.anchors.size(), false);
    impl_->prepared_ack = impl_->journal->prepare_with_cleanup(impl_->context.session_id, impl_->resource, impl_->kind,
        impl_->preparation, 64 + p.anchors.size() * 4, &error); return impl_->prepared_ack;
}
bool ControlCleanupFileJournal::prepare(const FileObjectIntent& i) {
    std::lock_guard lock(impl_->mutex); Bytes b; std::string error;
    if (!impl_->next(i) || !encode_control_cleanup_file_intent(i, b, &error)) return false;
    impl_->last = i; impl_->sequence = i.sequence; impl_->intent = std::move(b); impl_->result.clear(); impl_->pending = true; impl_->authorized = impl_->veto = false;
    if (i.api == FileObjectApi::Open) impl_->open_known = false;
    if (i.cleanup != impl_->retiring) return false;
    if (impl_->recovery && !i.cleanup && !impl_->recovery->current(*impl_->recovery_security, impl_->recovery_clock(), &error)) return false;
    if (impl_->resume && !i.cleanup) {
        if (!impl_->resume_revocation->admitted() || !impl_->resume->current(*impl_->recovery_security, impl_->recovery_clock(), &error)) return false;
        if (!impl_->recovery_sidecar) {
            if ((i.api == FileObjectApi::Read || i.api == FileObjectApi::Seek) && impl_->resume_prefix) return false;
            if ((i.api == FileObjectApi::Write || i.api == FileObjectApi::Flush) && !impl_->resume_truncated) return false;
            if (i.api == FileObjectApi::Write && (impl_->position > impl_->resume->offer().size || i.requested > impl_->resume->offer().size - impl_->position)) return false;
        }
    }
    if (impl_->source && !i.cleanup) {
        if (i.api == FileObjectApi::Open && (!impl_->source->creation_authorized() || !impl_->source_access || !impl_->source_access->ready())) return false;
        if ((i.api == FileObjectApi::Read || i.api == FileObjectApi::Seek) &&
            !impl_->source->native_authorized(i.sequence, i.handle, static_cast<uint8_t>(i.api), i.offset, i.requested)) return false;
    }
    // Retain a valid original attempt even when receive permission vetoes it, so
    // the owner's NotSubmitted observation can reconcile the same sequence.
    if (impl_->receive) {
        const auto& offer = impl_->receive->binding().offer;
        if (impl_->sidecar) {
            std::array<uint8_t, 32> hash{}; SHA256(impl_->sidecar_bytes.data(), impl_->sidecar_bytes.size(), hash.data());
            if (i.api == FileObjectApi::Write && (!impl_->receive->creation_authorized() || impl_->sidecar_written || impl_->position || i.requested != impl_->sidecar_bytes.size() || i.digest != hash)) return false;
            if (i.api == FileObjectApi::Flush && (!impl_->receive->creation_authorized() || !impl_->sidecar_written || impl_->sidecar_flush_sequence ||
                !impl_->position_known || impl_->position != impl_->sidecar_bytes.size())) return false;
            if (i.api == FileObjectApi::Publish) return false;
        } else {
            if (i.api == FileObjectApi::Read || i.api == FileObjectApi::Seek) return false;
            if (i.api == FileObjectApi::Write && (!impl_->receive->write_authorized() || impl_->position > offer.size || i.requested > offer.size - impl_->position)) return false;
            if (i.api == FileObjectApi::Flush && !impl_->receive->flush_authorized()) return false;
            if (i.api == FileObjectApi::Publish && (!impl_->receive->publish_authorized() || !impl_->position_known || impl_->position != offer.size || i.leaf != offer.final_leaf)) return false;
        }
    }
    impl_->authorized = i.cleanup ? impl_->journal->cleanup_intent(impl_->context.session_id, impl_->resource, i.sequence, impl_->intent, &error) :
        impl_->journal->effect_intent(impl_->context.session_id, impl_->resource, i.sequence, impl_->intent, &error); return impl_->authorized;
}
bool ControlCleanupFileJournal::not_submitted(const FileObjectIntent& i) {
    std::lock_guard lock(impl_->mutex); Bytes b; std::string error;
    if (impl_->fatal || !impl_->pending || !impl_->result.empty() || i.sequence != impl_->sequence ||
        !encode_control_cleanup_file_intent(i, b, &error) || b != impl_->intent) return false;
    impl_->authorized = false; impl_->veto = true; if (i.api == FileObjectApi::Open) impl_->open_known = true; return true;
}
bool ControlCleanupFileJournal::complete(const FileObjectResult& r) {
    std::lock_guard lock(impl_->mutex); Bytes b; std::string error;
    if (impl_->fatal || !impl_->authorized || impl_->veto || r.sequence != impl_->sequence || r.api != impl_->last.api ||
        !encode_control_cleanup_file_result(r, b, &error) || (r.api != FileObjectApi::Open && r.api != FileObjectApi::Probe && r.handle != impl_->last.handle)) return false;
    if (!impl_->result.empty()) { if (b != impl_->result) { impl_->fatal = true; return false; } }
    else { impl_->result = b; impl_->original_result = r; impl_->observe(r); }
    if (impl_->fatal) return false;
    ControlCleanupResource saved; bool exists;
    if (!impl_->snapshot(saved, exists, &error) || !exists || saved.effect_sequence != r.sequence || saved.effect_intent != impl_->intent || saved.effect_not_submitted) return false;
    if (!saved.effect_pending) { if (saved.effect_result != b) { impl_->fatal = true; return false; } }
    else if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, r.sequence, b, &error)) return false;
    impl_->pending = false; return true;
}
bool ControlCleanupFileJournal::begin_retirement(std::string* error) { std::lock_guard lock(impl_->mutex); return impl_->retire(error); }
FileObjectRecovery ControlCleanupFileJournal::recover_cleanup(uint64_t sequence) {
    std::lock_guard lock(impl_->mutex); std::string error;
    if (impl_->fatal || sequence != impl_->sequence || !impl_->retire(&error)) return FileObjectRecovery::Blocked;
    ControlCleanupResource r; bool exists; if (!impl_->snapshot(r, exists, &error)) return FileObjectRecovery::Blocked;
    if (!exists) return sequence ? FileObjectRecovery::Blocked : FileObjectRecovery::NoPreparation;
    if (!sequence) { if (r.effect_sequence || r.effect_pending) return FileObjectRecovery::Blocked; }
    else if (impl_->veto) {
        if (r.effect_sequence == sequence && !r.effect_pending) { if (!r.effect_not_submitted || r.effect_intent != impl_->intent) return FileObjectRecovery::Blocked; }
        else { if (r.effect_pending ? (r.effect_sequence != sequence || r.effect_intent != impl_->intent) : r.effect_sequence + 1 != sequence) return FileObjectRecovery::Blocked;
            if (!impl_->journal->effect_not_submitted(impl_->context.session_id, impl_->resource, sequence, impl_->intent, &error)) return FileObjectRecovery::Blocked; }
    } else {
        if (!impl_->authorized || impl_->result.empty() || r.effect_sequence != sequence || r.effect_intent != impl_->intent || r.effect_not_submitted) return FileObjectRecovery::Blocked;
        if (r.effect_pending) { if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, sequence, impl_->result, &error)) return FileObjectRecovery::Blocked; }
        else if (r.effect_result != impl_->result) return FileObjectRecovery::Blocked;
    }
    impl_->pending = false; return (impl_->barrier && !impl_->barrier->verified()) || (impl_->receive && !impl_->receive->verified()) ||
        (impl_->source && !impl_->source->verified()) ? FileObjectRecovery::Blocked : FileObjectRecovery::Retiring;
}
bool ControlCleanupFileJournal::complete_retirement(const FileObjectCleanupStatus& s, std::string* error) {
    std::shared_ptr<IOriginalDirectoryBorrow> borrow; std::shared_ptr<ControlCleanupDirectoryBorrowJournal> plan;
    {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->bound || !impl_->retiring || impl_->fatal || impl_->pending || !s.complete() || s.object_id != impl_->object || s.mode != impl_->mode ||
        (impl_->attempted && impl_->barrier && !impl_->barrier->verified()) ||
        (impl_->attempted && impl_->receive && !impl_->receive->verified()) ||
        (impl_->attempted && impl_->source && !impl_->source->verified()) ||
        s.sequence != impl_->sequence || s.open_known != impl_->open_known || s.opened != impl_->opened || s.identity_known != impl_->identity_known || s.identity != impl_->original ||
        s.position_known != impl_->position_known || s.position != impl_->position || s.data_flushed != impl_->flushed || s.published != impl_->published || s.published_leaf != impl_->published_leaf ||
        s.publication_uncertain != impl_->publication_uncertain || s.publication_observed != impl_->publication_observed || s.publication_attempted_leaf != impl_->publication_attempted_leaf ||
        s.delete_accepted != impl_->deleted || s.file_closed != (impl_->file == 0) || s.probe_closed != (impl_->probe == 0) || s.namespace_resolved != impl_->resolved)
        return fail(error, "original file has not proved its exact effect, position, handles and disposition");
    ControlCleanupResource r; bool exists; if (!impl_->snapshot(r, exists, error)) return false;
    if (!exists) { impl_->verified = true; }
    else {
    if (!std::all_of(impl_->anchors_closed.begin(), impl_->anchors_closed.end(), [](bool v) { return v; })) return fail(error, "original file directory anchors have not proved closure");
    const auto data = impl_->terminal_proof(s);
    if (r.disposition == ControlCleanupDisposition::Verified) { if (r.retirement_evidence != data) return fail(error, "original file terminal proof conflicts with its exact result"); }
    else if (r.effect_pending || r.effect_sequence != impl_->sequence || !impl_->journal->verify(impl_->context.session_id, impl_->resource, data, error)) return false;
    impl_->verified = true;
    }
    borrow = impl_->borrow; plan = impl_->borrow_plan;
    }
    return borrow ? borrow->finish(error) : !plan || plan->retire_unused();
}
bool ControlCleanupFileJournal::retire_unused(std::string* error) {
    std::shared_ptr<ControlCleanupDirectoryBorrowJournal> plan;
    { std::lock_guard lock(impl_->mutex); if (impl_->bound || impl_->attempted || impl_->sequence) return fail(error, "bound file cannot claim an unused factory");
      if (!impl_->retire(error) || !impl_->verified) return false; plan = impl_->borrow_plan; }
    return !plan || plan->retire_unused();
}
bool ControlCleanupFileJournal::verified() const { std::lock_guard lock(impl_->mutex); return impl_->verified && (!impl_->borrow_plan || impl_->borrow_plan->verified()) && (!impl_->borrow || impl_->borrow->released()); }
bool ControlCleanupFileJournal::native_verified() const { std::unique_lock lock(impl_->mutex, std::try_to_lock); return lock.owns_lock() && impl_->verified; }
bool ControlCleanupFileJournal::native_opened() const { std::lock_guard lock(impl_->mutex); return impl_->opened; }
bool ControlCleanupFileJournal::attach_parent_plan(const std::shared_ptr<ControlCleanupDirectoryBorrowJournal>& plan) {
    std::lock_guard lock(impl_->mutex); if (!plan || impl_->borrow_plan || impl_->bound || impl_->attempted || impl_->retiring) return false; impl_->borrow_plan = plan; return true;
}
bool ControlCleanupFileJournal::attach_parent(const std::shared_ptr<IOriginalDirectoryBorrow>& borrow) {
    std::lock_guard lock(impl_->mutex);
    if (!borrow || !impl_->bound || impl_->borrow || impl_->attempted || impl_->sequence || !impl_->borrow_plan ||
        borrow->binding().resource != impl_->borrow_plan->resource_id() || borrow->binding().object != impl_->borrow_plan->object_id() ||
        borrow->binding().child != DirectoryChildRef{impl_->resource, impl_->object, DirectoryChildKind::File}) return false;
    impl_->borrow = borrow; return true;
}
bool ControlCleanupFileJournal::attach_cleanup_barrier(const std::shared_ptr<ControlCleanupBarrierJournal>& barrier, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (!barrier || impl_->barrier || impl_->bound || impl_->attempted || impl_->retiring || !barrier->belongs_to(impl_->journal, impl_->context, impl_->kind))
        return fail(error, "file lifetime barrier belongs to another original owner or scope");
    impl_->barrier = barrier; return barrier->register_original({impl_->resource, impl_->object, CleanupBarrierMemberKind::File}, error);
}
bool ControlCleanupFileJournal::attach_receive(const std::shared_ptr<ControlCleanupReceiveJournal>& receive, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (!receive || impl_->receive || impl_->bound || impl_->attempted || impl_->retiring || impl_->mode != FileObjectMode::Staging || !impl_->borrow_plan || !impl_->barrier ||
        !receive->belongs_to(impl_->journal, impl_->context, impl_->resource, impl_->object) || receive->binding().barrier != impl_->barrier->reference())
        return fail(error, "receiver belongs to another original file, admission or lifetime barrier");
    impl_->receive = receive; return true;
}
bool ControlCleanupFileJournal::attach_source(const std::shared_ptr<ControlCleanupSourceJournal>& source, const FileAccessScopeUse& use, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (!source || impl_->source || impl_->bound || impl_->attempted || impl_->retiring || impl_->mode != FileObjectMode::Source || !impl_->barrier ||
        !source->belongs_to(impl_->journal, impl_->context, impl_->resource, impl_->object) || source->binding().barrier != impl_->barrier->reference() ||
        !use.ready() || use.preparation() != source->binding().access) return fail(error, "source reader belongs to another original file/access/lifetime");
    impl_->source = source; impl_->source_access = use; return true;
}
bool ControlCleanupFileJournal::source_evidence(const FileSourceBinding& binding, FileSourceNativeEvidence& out, std::string* error) const {
    out = {}; std::unique_lock lock(impl_->mutex, std::try_to_lock);
    if (!lock.owns_lock() || !impl_->source || impl_->source->binding() != binding || !impl_->attempted || impl_->fatal || !impl_->sequence)
        return fail(error, "source native evidence lacks its exact original file binding or returned observation");
    out.sequence = impl_->sequence; out.handle = impl_->last.handle; out.api = static_cast<uint8_t>(impl_->last.api);
    out.offset = impl_->last.offset; out.requested = impl_->last.requested; out.length = impl_->original_length; out.position = impl_->position; out.identity = impl_->original;
    SHA256(impl_->preparation.data(), impl_->preparation.size(), out.preparation.data());
    out.intent = impl_->intent; out.result = impl_->result; out.submitted = impl_->authorized && !impl_->veto;
    out.observed = !impl_->result.empty(); out.acknowledged = out.observed && !impl_->pending && out.submitted;
    if (out.observed) { const auto& r = impl_->original_result; out.transferred = r.transferred; out.bytes = r.digest;
        out.succeeded = r.values[0] && (impl_->last.api != FileObjectApi::Read || r.values[1]) &&
            (impl_->last.api != FileObjectApi::QueryIdentity || r.values[1] && r.values[2]); }
    return true;
}
bool ControlCleanupFileJournal::sidecar_source(FileReceiveSidecarBinding& out, std::string* error) const {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->receive || impl_->sidecar || !impl_->receive->binding().sidecar_required || !impl_->receive->creation_authorized() ||
        !impl_->prepared_ack || impl_->retiring || impl_->pending || impl_->fatal || !impl_->opened || !impl_->identity_known ||
        !impl_->position_known || impl_->position || impl_->published || impl_->deleted)
        return fail(error, "sidecar needs the confirmed original empty payload object");
    out.receive = impl_->receive->binding(); out.payload_identity = impl_->original; out.payload_parent = impl_->origin.parent;
    SHA256(impl_->preparation.data(), impl_->preparation.size(), out.payload_preparation.data()); return true;
}
bool ControlCleanupFileJournal::attach_sidecar(const std::shared_ptr<ControlCleanupReceiveJournal>& receive,
    const std::shared_ptr<ControlCleanupFileJournal>& payload, const FileReceiveSidecarBinding& binding, std::string* error) {
    FileReceiveSidecarBinding original; Bytes encoded;
    if (!receive || !payload || payload.get() == this || !payload->sidecar_source(original, error) || original != binding ||
        !encode_file_receive_sidecar(binding, encoded, error)) return fail(error, "sidecar does not describe its original confirmed payload");
    std::lock_guard lock(impl_->mutex);
    if (impl_->receive || impl_->bound || impl_->attempted || impl_->retiring || impl_->mode != FileObjectMode::Staging || !impl_->borrow_plan || !impl_->barrier ||
        !receive->belongs_to(impl_->journal, impl_->context, binding.receive.file_resource, binding.receive.file_object) || binding.receive.barrier != impl_->barrier->reference() ||
        binding.receive.file_resource == impl_->resource || binding.receive.resource == impl_->resource || binding.receive.file_object == impl_->object || binding.receive.object == impl_->object)
        return fail(error, "sidecar belongs to another original admission or lifetime barrier");
    impl_->receive = receive; impl_->sidecar = binding; impl_->sidecar_bytes = std::move(encoded); return true;
}
bool ControlCleanupFileJournal::sidecar_evidence(FileReceiveSidecarBinding& out, Bytes& evidence) const {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->sidecar || !impl_->prepared_ack || impl_->pending || impl_->fatal || impl_->retiring || !impl_->opened || !impl_->identity_known ||
        !impl_->sidecar_written || !impl_->flushed || !impl_->sidecar_flush_sequence || !impl_->position_known || impl_->position != impl_->sidecar_bytes.size() || impl_->published || impl_->deleted) return false;
    out = *impl_->sidecar; evidence = {'C','S','F','1'}; number(evidence, impl_->resource); text(evidence, impl_->object);
    impl_->hash_preparation(evidence); identity(evidence, impl_->original); number(evidence, impl_->sidecar_flush_sequence); return true;
}
bool ControlCleanupFileJournal::checkpoint_evidence(const FileReceiveCheckpoint& checkpoint, Bytes& evidence) const {
    evidence.clear(); std::lock_guard lock(impl_->mutex);
    if (!impl_->receive || impl_->sidecar || !checkpoint.binding.sidecar_required || checkpoint.binding != impl_->receive->binding() ||
        !impl_->prepared_ack || impl_->pending || impl_->fatal || impl_->retiring || !impl_->opened || !impl_->identity_known ||
        !impl_->position_known || impl_->position != checkpoint.offset || !impl_->flushed || impl_->published || impl_->deleted ||
        impl_->last.api != FileObjectApi::Flush || impl_->sequence != checkpoint.flush_sequence || impl_->result.empty()) return false;
    evidence = {'C','P','F','1'}; number(evidence, impl_->resource); text(evidence, impl_->object);
    impl_->hash_preparation(evidence); identity(evidence, impl_->original); number(evidence, impl_->position); number(evidence, impl_->sequence);
    hash(evidence, impl_->intent); hash(evidence, impl_->result); return true;
}
}
