#include "chast/control_cleanup_directory.h"
#include "chast/control_cleanup_directory_borrow.h"
#include "chast/control_cleanup_barrier.h"
#include "chast/file_owner.h"
#include <openssl/sha.h>
#include <algorithm>
#include <mutex>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
bool fail(std::string* error, const char* message) { if (error) *error = message; return false; }
void number(Bytes& b, uint64_t v, unsigned width = 8) { for (unsigned n = 0; n < width; ++n) b.push_back(static_cast<uint8_t>(v >> (8 * n))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 2); b.insert(b.end(), s.begin(), s.end()); }
void path(Bytes& b, const std::wstring& s) { number(b, s.size(), 2); for (auto c : s) number(b, static_cast<uint16_t>(c), 2); }
bool nonce(const std::string& s) {
    return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
bool path_ok(const std::wstring& s) {
    if (s.empty() || s.size() > 14000) return false;
    for (size_t n = 0; n < s.size(); ++n) {
        const auto c = static_cast<uint32_t>(s[n]);
        if (!c || c > 0xffff || (c >= 0xdc00 && c <= 0xdfff)) return false;
        if (c >= 0xd800 && c <= 0xdbff && (++n == s.size() || s[n] < 0xdc00 || s[n] > 0xdfff)) return false;
    }
    return true;
}
bool kind_ok(ControlCleanupResourceKind k) {
    return k == ControlCleanupResourceKind::ClipboardStaging || k == ControlCleanupResourceKind::FileReceive || k == ControlCleanupResourceKind::FileSource;
}
bool plain(const DirectoryIdentity& i) {
    return i.created && std::any_of(i.file_id.begin(), i.file_id.end(), [](auto b) { return b; }) && (i.attributes & 0x10) && !(i.attributes & 0x400);
}
void identity(Bytes& b, const DirectoryIdentity& i) {
    number(b, i.volume); b.insert(b.end(), i.file_id.begin(), i.file_id.end()); number(b, i.created); number(b, i.attributes, 4); number(b, i.links, 4);
}
bool handle_ok(uint64_t h) { return h && h != UINT64_MAX; }
bool api_ok(DirectoryApi a) { return a >= DirectoryApi::Create && a <= DirectoryApi::CloseAnchor; }
bool missing(uint32_t e) { return e == 2 || e == 3; }
bool nt_success(uint32_t value) { return static_cast<int32_t>(value) >= 0; }
Bytes proof(const std::string& object, uint64_t sequence, bool created, const DirectoryIdentity& original) {
    Bytes b{'C', 'D', 'E', '1'}; text(b, object); number(b, sequence); number(b, created, 1); identity(b, original); return b;
}
}
bool encode_control_cleanup_directory_preparation(const DirectoryPreparation& p, ControlCleanupResourceKind kind, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!kind_ok(kind) || !nonce(p.object_id) || !p.process.pid || !p.process.created || p.process.sid.empty() || p.process.sid.size() > 512 ||
        p.process.sid.find('\0') != std::string::npos || !path_ok(p.parent) || !std::filesystem::path(p.parent).is_absolute() ||
        (p.named_child ? !p.borrowed_parent || !valid_file_object_leaf(p.leaf) : p.leaf != L"chast-directory-" + std::wstring(p.object_id.begin(), p.object_id.end())) ||
        (p.borrowed_parent ? !p.anchors.empty() : p.anchors.empty()) || p.anchors.size() > 64 ||
        (p.cleanup_barrier && (!valid_cleanup_barrier_ref(*p.cleanup_barrier) || p.cleanup_barrier->object == p.object_id ||
            (p.borrowed_parent && (p.cleanup_barrier->resource == p.borrowed_parent->child.resource || p.cleanup_barrier->resource == p.borrowed_parent->parent_resource || p.cleanup_barrier->resource == p.borrowed_parent->resource)))))
        return fail(error, "directory preparation does not name its original parent/process/nonce");
    Bytes b{'C', 'D', 'A', '1'}; number(b, 16 + static_cast<uint8_t>(kind)); text(b, p.object_id);
    if (p.named_child) { b[3] = '4'; number(b, bool(p.cleanup_barrier), 1); }
    else if (p.cleanup_barrier) { b[3] = '3'; number(b, bool(p.borrowed_parent), 1); }
    if (p.borrowed_parent) {
        Bytes binding; const auto& borrowed = *p.borrowed_parent;
        if (borrowed.child.object != p.object_id || borrowed.child.kind != DirectoryChildKind::Directory || borrowed.process != p.process || borrowed.path != p.parent ||
            !encode_directory_borrow_binding(borrowed, binding, error)) return fail(error, "directory preparation has a foreign original parent binding");
        if (!p.cleanup_barrier && !p.named_child) b[3] = '2'; number(b, binding.size(), 2); b.insert(b.end(), binding.begin(), binding.end());
    }
    if (p.cleanup_barrier) { number(b, p.cleanup_barrier->resource); text(b, p.cleanup_barrier->object); }
    number(b, p.process.pid, 4); number(b, p.process.session, 4); number(b, p.process.created); text(b, p.process.sid);
    path(b, p.parent); path(b, p.leaf); number(b, p.anchors.size(), 1);
    for (size_t n = 0; n != p.anchors.size(); ++n) {
        const auto& a = p.anchors[n];
        if (!handle_ok(a.handle) || !plain(a.identity) || std::any_of(p.anchors.begin(), p.anchors.begin() + n, [&](const auto& other) { return other.handle == a.handle; }))
            return fail(error, "directory parent anchors are not distinct verified original handles");
        number(b, a.handle); identity(b, a.identity);
    }
    if (b.size() > 32768) return fail(error, "directory preparation exceeds the durable payload limit");
    out.swap(b); return true;
}
bool encode_control_cleanup_directory_intent(const DirectoryIntent& i, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!nonce(i.object_id) || !i.sequence || !api_ok(i.api) || (i.api == DirectoryApi::Probe ? i.handle != 0 : !handle_ok(i.handle)) ||
        (i.api != DirectoryApi::CloseAnchor && i.anchor) || i.anchor >= 64 ||
        (i.api == DirectoryApi::Create ? i.cleanup : i.api != DirectoryApi::QueryIdentity && !i.cleanup))
        return fail(error, "directory intent does not name an exact original handle/API");
    Bytes b{'C', 'D', 'I', '1'}; text(b, i.object_id); number(b, i.sequence); number(b, static_cast<uint8_t>(i.api), 1);
    number(b, i.handle); number(b, i.anchor, 4); number(b, i.cleanup, 1); out.swap(b); return true;
}
bool encode_control_cleanup_directory_result(const DirectoryResult& r, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!r.sequence || !api_ok(r.api)) return fail(error, "directory result has no original sequence/API");
    const unsigned expected = r.api == DirectoryApi::QueryIdentity ? 3 : r.api == DirectoryApi::Probe && r.values[0] ? 15 : 1;
    if (r.executed != expected || (r.api == DirectoryApi::Probe ? (r.values[0] ? !handle_ok(r.handle) : r.handle != 0) :
        r.api != DirectoryApi::Create && !handle_ok(r.handle)) || (r.api != DirectoryApi::Create && (r.information || r.io_status)))
        return fail(error, "directory result does not preserve its exact executed API group");
    for (unsigned n = 0; n != 4; ++n) {
        if (!(r.executed & (1u << n)) && (r.values[n] || r.errors[n])) return fail(error, "unexecuted directory API has a fabricated return");
        if ((r.executed & (1u << n)) && (r.api == DirectoryApi::Create ? nt_success(r.values[n]) : r.values[n] != 0) && r.errors[n])
            return fail(error, "successful directory return has a fabricated failure error");
    }
    if (r.api != DirectoryApi::QueryIdentity && r.api != DirectoryApi::Probe && r.identity != DirectoryIdentity{})
        return fail(error, "non-query directory result has fabricated identity output");
    const unsigned id_at = r.api == DirectoryApi::Probe ? 1 : 0;
    if ((r.api == DirectoryApi::QueryIdentity || r.api == DirectoryApi::Probe) &&
        ((!r.values[id_at] && (r.identity.volume || r.identity.file_id != std::array<uint8_t, 16>{})) ||
         (!r.values[id_at + 1] && (r.identity.created || r.identity.attributes || r.identity.links))))
        return fail(error, "failed directory identity query has fabricated output");
    Bytes b{'C', 'D', 'R', '1'}; number(b, r.sequence); number(b, static_cast<uint8_t>(r.api), 1); number(b, r.executed, 1);
    number(b, r.handle); number(b, r.information); number(b, r.io_status, 4);
    for (unsigned n = 0; n != 4; ++n) { number(b, r.values[n], 4); number(b, r.errors[n], 4); }
    identity(b, r.identity); out.swap(b); return true;
}
struct ControlCleanupDirectoryJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    ControlCleanupResourceKind kind = ControlCleanupResourceKind::ClipboardStaging;
    uint64_t resource = 0, sequence = 0, root = 0, probe = 0;
    std::string object;
    std::wstring child_name;
    DirectoryPreparation origin;
    DirectoryIntent last;
    DirectoryIdentity original;
    Bytes preparation, intent, result;
    std::vector<bool> anchors_closed;
    std::shared_ptr<IOriginalDirectoryBorrow> borrow;
    std::shared_ptr<ControlCleanupDirectoryBorrowJournal> borrow_plan;
    std::vector<std::shared_ptr<ControlCleanupDirectoryBorrowJournal>> child_borrows;
    std::shared_ptr<ControlCleanupBarrierJournal> barrier;
    bool bound = false, prepared_attempted = false, prepared_ack = false, cleanup_prepared = false;
    bool retiring = false, pending = false, authorized = false, veto = false, fatal = false, verified = false;
    bool creation_known = true, created = false, identity_known = false, deleted = false, resolved = false, create_failed = false;
    mutable std::mutex mutex;
    bool children_verified() const { return std::all_of(child_borrows.begin(), child_borrows.end(), [](const auto& b) { return b->verified(); }); }
    uint64_t parent_handle() const { return origin.borrowed_parent ? origin.borrowed_parent->root.handle : origin.anchors.back().handle; }
    Bytes terminal_proof() const {
        auto b = proof(object, sequence, created, original);
        if (borrow || !child_borrows.empty()) {
            b[3] = '2'; number(b, bool(borrow), 1);
            if (borrow) { Bytes encoded; std::array<uint8_t, 32> hash{}; encode_directory_borrow_binding(borrow->binding(), encoded, nullptr);
                SHA256(encoded.data(), encoded.size(), hash.data()); b.insert(b.end(), hash.begin(), hash.end()); }
            number(b, child_borrows.size(), 2); for (const auto& child : child_borrows) { number(b, child->resource_id()); text(b, child->object_id()); }
        }
        if (barrier) { b[3] = '3'; number(b, bool(borrow || !child_borrows.empty()), 1); const auto ref = barrier->reference(); number(b, ref.resource); text(b, ref.object);
            const auto evidence = barrier->evidence(); std::array<uint8_t, 32> hash{}; SHA256(evidence.data(), evidence.size(), hash.data()); b.insert(b.end(), hash.begin(), hash.end()); }
        if (origin.named_child) { Bytes named{'C','D','E','4'}; text(named, object); number(named, b.size(), 4);
            named.insert(named.end(), b.begin(), b.end()); std::array<uint8_t, 32> hash{};
            SHA256(preparation.data(), preparation.size(), hash.data()); named.insert(named.end(), hash.begin(), hash.end()); b.swap(named); }
        return b;
    }
    bool snapshot(ControlCleanupResource& out, bool& exists, std::string* error) {
        exists = false;
        if (journal->requires_reopen() && !journal->reconcile(error)) return false;
        const auto sessions = journal->sessions();
        const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context; });
        if (s == sessions.end()) return fail(error, "original directory session context disappeared");
        const auto r = std::find_if(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; });
        if (r == s->resources.end()) return true;
        if (r->kind != kind || r->prepared != preparation) return fail(error, "directory preparation was replaced");
        out = *r; exists = true; return true;
    }
    bool retire(std::string* error) {
        ControlCleanupResource r; bool exists;
        if (!snapshot(r, exists, error)) return false;
        if (!exists) {
            if (sequence || prepared_ack) return fail(error, "original directory preparation disappeared");
            retiring = true; if (!bound) verified = true; return true;
        }
        if (r.disposition == ControlCleanupDisposition::Abandoned) return fail(error, "abandoned directory cannot become verified");
        if (r.disposition == ControlCleanupDisposition::Open && !journal->retire(context.session_id, resource, error)) return false;
        retiring = cleanup_prepared = true; return true;
    }
    bool next(const DirectoryIntent& i, bool check_phase = true) const {
        if (i.cleanup && barrier && !barrier->verified()) return false;
        if (!bound || !(i.cleanup ? cleanup_prepared : prepared_ack) || pending || fatal || verified || i.object_id != object ||
            sequence == UINT64_MAX || i.sequence != sequence + 1 || (check_phase && i.cleanup != retiring)) return false;
        switch (i.api) {
        case DirectoryApi::Create: return !sequence && !created && i.handle == parent_handle();
        case DirectoryApi::QueryIdentity: return created && root && i.handle == root;
        case DirectoryApi::Delete: return created && identity_known && !deleted && root && children_verified() && i.handle == root;
        case DirectoryApi::CloseRoot: return deleted && root && i.handle == root;
        case DirectoryApi::Probe: return !root && !probe && !resolved && (deleted || (create_failed && !creation_known));
        case DirectoryApi::CloseProbe: return probe && i.handle == probe;
        case DirectoryApi::CloseAnchor: return (!created || resolved) && !root && !probe && i.anchor < origin.anchors.size() &&
            !anchors_closed[i.anchor] && i.handle == origin.anchors[i.anchor].handle;
        }
        return false;
    }
    void observe(const DirectoryResult& r) {
        switch (last.api) {
        case DirectoryApi::Create:
            if (!nt_success(r.values[0]) && !r.handle) { create_failed = true; creation_known = r.values[0] == 0xc0000035u; }
            else if (nt_success(r.values[0]) && nt_success(r.io_status) && r.information == 2 && handle_ok(r.handle) &&
                (!origin.borrowed_parent || r.handle != origin.borrowed_parent->root.handle) &&
                std::none_of(origin.anchors.begin(), origin.anchors.end(), [&](const auto& a) { return a.handle == r.handle; })) {
                root = r.handle; created = creation_known = true;
            } else fatal = true;
            break;
        case DirectoryApi::QueryIdentity:
            if (r.values[0] && r.values[1] && plain(r.identity)) {
                if ((origin.borrowed_parent && origin.borrowed_parent->root.identity.same_object(r.identity)) ||
                    (identity_known && !original.same_object(r.identity))) fatal = true;
                else { original = r.identity; identity_known = true; }
            }
            break;
        case DirectoryApi::Delete: if (r.values[0]) deleted = true; break;
        case DirectoryApi::CloseRoot: if (r.values[0]) root = 0; break;
        case DirectoryApi::CloseProbe: if (r.values[0]) probe = 0; break;
        case DirectoryApi::CloseAnchor: if (r.values[0]) anchors_closed[last.anchor] = true; break;
        case DirectoryApi::Probe:
            if (!r.values[0]) { resolved = missing(r.errors[0]); if (create_failed && !created && resolved) creation_known = true; }
            else { probe = r.values[3] ? 0 : r.handle; resolved = created && r.values[1] && r.values[2] && !original.same_object(r.identity); }
            break;
        }
    }
};
ControlCleanupDirectoryJournal::ControlCleanupDirectoryJournal(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
ControlCleanupDirectoryJournal::~ControlCleanupDirectoryJournal() = default;
std::shared_ptr<ControlCleanupDirectoryJournal> ControlCleanupDirectoryJournal::allocate(std::shared_ptr<ControlCleanupJournal> journal,
    const ControlCleanupContext& context, uint64_t resource, ControlCleanupResourceKind kind, std::string* error) {
    if (error) error->clear();
    if (!journal || resource < 64 || !kind_ok(kind)) { fail(error, "directory needs an original actual resource scope"); return {}; }
    const auto sessions = journal->sessions();
    const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context && !s.ended; });
    if (s == sessions.end() || std::any_of(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; }) ||
        std::none_of(s->resources.begin(), s->resources.end(), [&](const auto& r) {
            return r.id == 16 + static_cast<uint8_t>(kind) && r.kind == kind && r.disposition == ControlCleanupDisposition::Open &&
                r.effect_pending && r.effect_sequence == 1 && r.effect_intent == Bytes({'C', 'S', 'I', '1', static_cast<uint8_t>(kind)});
        })) { fail(error, "directory has no live original application scope"); return {}; }
    auto p = std::make_unique<Impl>(); p->journal = std::move(journal); p->context = context; p->resource = resource; p->kind = kind;
    p->object = generate_control_cleanup_id(); if (!nonce(p->object)) { fail(error, "directory object nonce could not be generated"); return {}; }
    return std::shared_ptr<ControlCleanupDirectoryJournal>(new ControlCleanupDirectoryJournal(std::move(p)));
}
const std::string& ControlCleanupDirectoryJournal::object_id() const { return impl_->object; }
uint64_t ControlCleanupDirectoryJournal::resource_id() const { return impl_->resource; }
bool ControlCleanupDirectoryJournal::bind_original() {
    std::lock_guard lock(impl_->mutex); if (impl_->bound || impl_->retiring || impl_->verified ||
        (impl_->barrier && !impl_->barrier->ready_for({impl_->resource, impl_->object, CleanupBarrierMemberKind::Directory}))) return false; impl_->bound = true; return true;
}
DirectoryObserver ControlCleanupDirectoryJournal::observer() {
    DirectoryObserver o; o.object_id = impl_->object; const auto self = shared_from_this();
    o.child_name = impl_->child_name;
    if (impl_->barrier) o.cleanup_barrier = impl_->barrier->reference();
    o.prepare_owner = [self](const auto& p) { return self->prepare_owner(p); };
    o.prepare = [self](const auto& i) { return self->prepare(i); };
    o.not_submitted = [self](const auto& i) { return self->not_submitted(i); };
    o.complete = [self](const auto& r) { return self->complete(r); };
    o.recover_cleanup = [self](uint64_t s) { return self->recover_cleanup(s); }; return o;
}
bool ControlCleanupDirectoryJournal::prepare_owner(const DirectoryPreparation& p) {
    std::lock_guard lock(impl_->mutex); std::string error; Bytes encoded;
    if (!impl_->bound || impl_->retiring || impl_->prepared_attempted || p.object_id != impl_->object ||
        p.named_child != !impl_->child_name.empty() || (p.named_child && p.leaf != impl_->child_name) ||
        p.process != DirectoryProcess{impl_->context.process_id, impl_->context.os_session_id, impl_->context.process_created, impl_->context.store.owner_sid} ||
        (p.borrowed_parent ? !impl_->borrow || !impl_->borrow->ready() || *p.borrowed_parent != impl_->borrow->binding() || p.borrowed_parent->child.resource != impl_->resource : bool(impl_->borrow_plan)) ||
        (p.cleanup_barrier != (impl_->barrier ? std::optional<CleanupBarrierRef>(impl_->barrier->reference()) : std::nullopt)) ||
        (impl_->barrier && !impl_->barrier->ready_for({impl_->resource, impl_->object, CleanupBarrierMemberKind::Directory})) ||
        !encode_control_cleanup_directory_preparation(p, impl_->kind, encoded, &error)) return false;
    impl_->origin = p; impl_->preparation = std::move(encoded); impl_->prepared_attempted = true; impl_->anchors_closed.assign(p.anchors.size(), false);
    impl_->prepared_ack = impl_->journal->prepare_with_cleanup(impl_->context.session_id, impl_->resource, impl_->kind,
        impl_->preparation, 64 + p.anchors.size() * 4, &error); return impl_->prepared_ack;
}
bool ControlCleanupDirectoryJournal::prepare(const DirectoryIntent& i) {
    std::lock_guard lock(impl_->mutex); Bytes b; std::string error;
    if (!impl_->next(i, false) || !encode_control_cleanup_directory_intent(i, b, &error)) return false;
    impl_->last = i; impl_->sequence = i.sequence; impl_->intent = std::move(b); impl_->result.clear();
    impl_->pending = true; impl_->authorized = impl_->veto = false;
    if (i.api == DirectoryApi::Create) impl_->creation_known = false;
    if (i.cleanup != impl_->retiring) return false;
    impl_->authorized = i.cleanup ? impl_->journal->cleanup_intent(impl_->context.session_id, impl_->resource, i.sequence, impl_->intent, &error) :
        impl_->journal->effect_intent(impl_->context.session_id, impl_->resource, i.sequence, impl_->intent, &error);
    return impl_->authorized;
}
bool ControlCleanupDirectoryJournal::not_submitted(const DirectoryIntent& i) {
    std::lock_guard lock(impl_->mutex); Bytes b; std::string error;
    if (impl_->fatal || !impl_->pending || !impl_->result.empty() || i.sequence != impl_->sequence ||
        !encode_control_cleanup_directory_intent(i, b, &error) || b != impl_->intent) return false;
    impl_->authorized = false; impl_->veto = true;
    if (i.api == DirectoryApi::Create) impl_->creation_known = true; return true;
}
bool ControlCleanupDirectoryJournal::complete(const DirectoryResult& r) {
    std::lock_guard lock(impl_->mutex); Bytes b; std::string error;
    if (impl_->fatal || r.sequence != impl_->sequence || r.api != impl_->last.api || !impl_->authorized || impl_->veto ||
        !encode_control_cleanup_directory_result(r, b, &error) || (r.api != DirectoryApi::Create && r.api != DirectoryApi::Probe && r.handle != impl_->last.handle)) return false;
    if (!impl_->result.empty()) {
        if (b != impl_->result) { impl_->fatal = true; return false; }
    } else { impl_->result = b; impl_->observe(r); }
    if (impl_->fatal) return false;
    ControlCleanupResource saved; bool exists;
    if (!impl_->snapshot(saved, exists, &error) || !exists || saved.effect_sequence != r.sequence || saved.effect_intent != impl_->intent || saved.effect_not_submitted) return false;
    if (!saved.effect_pending) { if (saved.effect_result != b) { impl_->fatal = true; return false; } }
    else if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, r.sequence, b, &error)) return false;
    impl_->pending = false; return true;
}
bool ControlCleanupDirectoryJournal::begin_retirement(std::string* error) { std::lock_guard lock(impl_->mutex); return impl_->retire(error); }
DirectoryRecovery ControlCleanupDirectoryJournal::recover_cleanup(uint64_t sequence) {
    std::lock_guard lock(impl_->mutex); std::string error;
    if (impl_->fatal || sequence != impl_->sequence || !impl_->retire(&error)) return DirectoryRecovery::Blocked;
    ControlCleanupResource r; bool exists;
    if (!impl_->snapshot(r, exists, &error)) return DirectoryRecovery::Blocked;
    if (!exists) return sequence ? DirectoryRecovery::Blocked : DirectoryRecovery::NoPreparation;
    if (!sequence) { if (r.effect_sequence || r.effect_pending) return DirectoryRecovery::Blocked; }
    else if (impl_->veto) {
        if (r.effect_sequence == sequence && !r.effect_pending) {
            if (!r.effect_not_submitted || r.effect_intent != impl_->intent) return DirectoryRecovery::Blocked;
        } else {
            if (r.effect_pending ? (r.effect_sequence != sequence || r.effect_intent != impl_->intent) : r.effect_sequence + 1 != sequence)
                return DirectoryRecovery::Blocked;
            if (!impl_->journal->effect_not_submitted(impl_->context.session_id, impl_->resource, sequence, impl_->intent, &error)) return DirectoryRecovery::Blocked;
        }
    } else {
        if (!impl_->authorized || impl_->result.empty() || r.effect_sequence != sequence || r.effect_intent != impl_->intent || r.effect_not_submitted)
            return DirectoryRecovery::Blocked;
        if (r.effect_pending) { if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, sequence, impl_->result, &error)) return DirectoryRecovery::Blocked; }
        else if (r.effect_result != impl_->result) return DirectoryRecovery::Blocked;
    }
    impl_->pending = false; return impl_->barrier && !impl_->barrier->verified() ? DirectoryRecovery::Blocked : DirectoryRecovery::Retiring;
}
bool ControlCleanupDirectoryJournal::complete_retirement(const DirectoryCleanupStatus& s, std::string* error) {
    std::shared_ptr<IOriginalDirectoryBorrow> borrow; std::shared_ptr<ControlCleanupDirectoryBorrowJournal> plan;
    {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->bound || !impl_->retiring || impl_->fatal || impl_->pending || !s.complete() || s.object_id != impl_->object ||
        (impl_->prepared_attempted && impl_->barrier && !impl_->barrier->verified()) ||
        s.sequence != impl_->sequence || s.creation_known != impl_->creation_known || s.created != impl_->created ||
        s.identity_known != impl_->identity_known || s.identity != impl_->original || s.delete_accepted != impl_->deleted ||
        s.root_closed != (impl_->root == 0) || s.probe_closed != (impl_->probe == 0) || s.namespace_resolved != impl_->resolved || !s.children_closed || !impl_->children_verified())
        return fail(error, "original directory has not proved its exact handles and filesystem disposition");
    ControlCleanupResource r; bool exists;
    if (!impl_->snapshot(r, exists, error)) return false;
    if (!exists) { impl_->verified = true; }
    else {
    if (!std::all_of(impl_->anchors_closed.begin(), impl_->anchors_closed.end(), [](bool v) { return v; }))
        return fail(error, "original directory parent handles have not proved closure");
    const auto data = impl_->terminal_proof();
    if (r.disposition == ControlCleanupDisposition::Verified) {
        if (r.retirement_evidence != data) return fail(error, "directory terminal proof conflicts with its original outcome");
    } else if (r.effect_pending || r.effect_sequence != impl_->sequence ||
        !impl_->journal->verify(impl_->context.session_id, impl_->resource, data, error)) return false;
    impl_->verified = true;
    }
    borrow = impl_->borrow; plan = impl_->borrow_plan;
    }
    return borrow ? borrow->finish(error) : !plan || plan->retire_unused();
}
bool ControlCleanupDirectoryJournal::retire_unused(std::string* error) {
    std::shared_ptr<ControlCleanupDirectoryBorrowJournal> plan;
    {
    std::lock_guard lock(impl_->mutex);
    if (impl_->bound || impl_->prepared_attempted || impl_->sequence) return fail(error, "bound directory cannot claim an unused factory");
    if (!impl_->retire(error) || !impl_->verified) return false; plan = impl_->borrow_plan;
    }
    return !plan || plan->retire_unused();
}
bool ControlCleanupDirectoryJournal::verified() const { std::lock_guard lock(impl_->mutex); return impl_->verified && (!impl_->borrow_plan || impl_->borrow_plan->verified()) && (!impl_->borrow || impl_->borrow->released()); }
bool ControlCleanupDirectoryJournal::native_verified() const { std::lock_guard lock(impl_->mutex); return impl_->verified; }
bool ControlCleanupDirectoryJournal::attach_parent_plan(const std::shared_ptr<ControlCleanupDirectoryBorrowJournal>& plan) {
    std::lock_guard lock(impl_->mutex); if (!plan || impl_->borrow_plan || impl_->bound || impl_->prepared_attempted || impl_->retiring) return false; impl_->borrow_plan = plan; return true;
}
bool ControlCleanupDirectoryJournal::attach_parent(const std::shared_ptr<IOriginalDirectoryBorrow>& borrow) {
    std::lock_guard lock(impl_->mutex);
    if (!borrow || !impl_->bound || impl_->borrow || impl_->prepared_attempted || impl_->sequence || !impl_->borrow_plan ||
        borrow->binding().resource != impl_->borrow_plan->resource_id() || borrow->binding().object != impl_->borrow_plan->object_id() ||
        borrow->binding().child != DirectoryChildRef{impl_->resource, impl_->object, DirectoryChildKind::Directory}) return false;
    impl_->borrow = borrow; return true;
}
bool ControlCleanupDirectoryJournal::register_borrow(const std::shared_ptr<ControlCleanupDirectoryBorrowJournal>& borrow) {
    std::lock_guard lock(impl_->mutex);
    if (!borrow || impl_->retiring || impl_->verified || std::any_of(impl_->child_borrows.begin(), impl_->child_borrows.end(), [&](const auto& b) { return b->resource_id() == borrow->resource_id(); })) return false;
    impl_->child_borrows.push_back(borrow); return true;
}
bool ControlCleanupDirectoryJournal::authorize_borrow(const DirectoryBorrowBinding& b) const {
    std::lock_guard lock(impl_->mutex);
    return impl_->prepared_ack && !impl_->retiring && !impl_->pending && !impl_->fatal && impl_->created && impl_->identity_known && !impl_->deleted && impl_->root &&
        b.parent_resource == impl_->resource && b.parent_object == impl_->object && b.root.handle == impl_->root && b.root.identity == impl_->original && b.process == impl_->origin.process &&
        b.path == (std::filesystem::path(impl_->origin.parent) / impl_->origin.leaf).wstring() &&
        std::any_of(impl_->child_borrows.begin(), impl_->child_borrows.end(), [&](const auto& lease) { return lease->resource_id() == b.resource && lease->object_id() == b.object; });
}
bool ControlCleanupDirectoryJournal::attach_cleanup_barrier(const std::shared_ptr<ControlCleanupBarrierJournal>& barrier, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (!barrier || impl_->barrier || impl_->bound || impl_->prepared_attempted || impl_->retiring || !barrier->belongs_to(impl_->journal, impl_->context, impl_->kind))
        return fail(error, "directory lifetime barrier belongs to another original owner or scope");
    impl_->barrier = barrier; return barrier->register_original({impl_->resource, impl_->object, CleanupBarrierMemberKind::Directory}, error);
}
bool ControlCleanupDirectoryJournal::name_child(const std::wstring& name, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->borrow_plan || impl_->bound || impl_->prepared_attempted || impl_->retiring || !impl_->child_name.empty() || !valid_file_object_leaf(name))
        return fail(error, "named directory needs its unused original parent plan and one exact safe component");
    impl_->child_name = name; return true;
}
}
