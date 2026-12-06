#include "chast/control_cleanup_file_access.h"
#include <openssl/sha.h>
#include <algorithm>
#include <mutex>
#include <map>
#include "chast/control_cleanup_file_access_scope.h"

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
bool fail(std::string* e, const char* s) { if (e) *e = s; return false; }
void number(Bytes& b, uint64_t v, unsigned width = 8) { for (unsigned n = 0; n != width; ++n) b.push_back(static_cast<uint8_t>(v >> (8 * n))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 2); b.insert(b.end(), s.begin(), s.end()); }
void hash(Bytes& b, const Bytes& input) { std::array<uint8_t, 32> h{}; SHA256(input.data(), input.size(), h.data()); b.insert(b.end(), h.begin(), h.end()); }
bool nonce(const std::string& s) { return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }); }
bool api_ok(FileAccessApi api) { return api >= FileAccessApi::OpenProcess && api <= FileAccessApi::ReturnBorrow; }
bool borrowing(FileAccessApi api) { return api >= FileAccessApi::Revalidate; }
bool handle_ok(uint64_t h) { return h && h != UINT64_MAX; }
void identity(Bytes& b, const FileAccessIdentity& id) {
    number(b, id.token); number(b, id.authentication); number(b, id.modified); number(b, static_cast<uint64_t>(id.expires));
    number(b, id.type, 4); number(b, id.impersonation, 4); number(b, id.groups, 4); number(b, id.privileges, 4); number(b, id.session, 4); text(b, id.sid);
}
}
bool encode_file_access_borrow(const FileAccessBorrowBinding& p, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!nonce(p.object) || !nonce(p.owner) || p.object == p.owner || !valid_cleanup_barrier_ref(p.call) ||
        p.call.object == p.object || p.call.object == p.owner || !handle_ok(p.handle) || !valid_file_access_identity(p.identity))
        return fail(error, "access borrow lacks its distinct original owner/call/token identity");
    Bytes b{'C','A','B','1'}; text(b, p.object); text(b, p.owner); number(b, p.call.resource); text(b, p.call.object);
    number(b, p.handle); identity(b, p.identity); out.swap(b); return true;
}
bool encode_file_access_preparation(const FileAccessPreparation& p, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!nonce(p.object) || !p.process.pid || !p.process.created || p.process.sid.empty() || p.process.sid.size() > 512 ||
        p.process.sid.find('\0') != std::string::npos || (p.supplied ? !handle_ok(p.source) : p.source != 0))
        return fail(error, "access preparation lacks its original process, nonce and precise source reference");
    Bytes b{'C','A','O','1'}; text(b, p.object); number(b, p.process.pid, 4); number(b, p.process.session, 4); number(b, p.process.created);
    text(b, p.process.sid); number(b, p.supplied, 1); number(b, p.source); out.swap(b); return true;
}
bool encode_file_access_intent(const FileAccessIntent& i, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!nonce(i.object) || !i.sequence || !api_ok(i.api) || (i.api == FileAccessApi::OpenProcess ? i.handle != 0 : !handle_ok(i.handle)) ||
        (i.api != FileAccessApi::ReturnBorrow && i.cleanup != (i.api == FileAccessApi::Close || i.api == FileAccessApi::ReleaseSource)) ||
        borrowing(i.api) != i.borrow.has_value())
        return fail(error, "access intent has no exact original API/handle and ordinary/cleanup classification");
    Bytes b{'C','A','I','1'}; text(b, i.object); number(b, i.sequence); number(b, static_cast<uint8_t>(i.api), 1); number(b, i.handle); number(b, i.cleanup, 1);
    if (i.borrow) { Bytes binding; if (i.borrow->owner != i.object || i.borrow->handle != i.handle || !encode_file_access_borrow(*i.borrow, binding, error)) return false;
        b[3] = '2'; number(b, binding.size(), 2); b.insert(b.end(), binding.begin(), binding.end()); }
    out.swap(b); return true;
}
bool encode_file_access_result(const FileAccessResult& r, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    const bool acquisition = r.api == FileAccessApi::OpenProcess || r.api == FileAccessApi::Duplicate;
    if (!r.sequence || !api_ok(r.api) || (r.api == FileAccessApi::User ? (r.executed != 1 && r.executed != 3 && r.executed != 7) : r.executed != 1) ||
        (acquisition ? (r.values[0] ? !handle_ok(r.handle) : r.handle != 0) : !handle_ok(r.handle)) || r.identity.sid.size() > 512 || r.identity.sid.find('\0') != std::string::npos ||
        borrowing(r.api) != r.borrow.has_value() || (r.api == FileAccessApi::ReturnBorrow ? r.exit_evidence.empty() || r.exit_evidence.size() > kFileAccessExitEvidenceLimit : !r.exit_evidence.empty()))
        return fail(error, "access result lacks its actual original return and executed query mask");
    for (unsigned n = 0; n != 3; ++n) {
        if (!(r.executed & (1u << n)) && (r.values[n] || r.errors[n])) return fail(error, "access result claims an unexecuted subquery");
        if (r.values[n] && r.errors[n]) return fail(error, "successful access return has a last-error value");
    }
    if (r.api == FileAccessApi::User && (r.executed > 1 && (r.values[0] || r.errors[0] != 122 || r.required < 8 || r.required > 65536) ||
        r.executed == 7 && !r.values[1])) return fail(error, "access SID query lacks its original buffer-size/fill sequence");
    Bytes b{'C','A','R','1'}; number(b, r.sequence); number(b, static_cast<uint8_t>(r.api), 1); number(b, r.executed, 1); number(b, r.handle);
    for (auto v : r.values) number(b, v, 4); for (auto e : r.errors) number(b, e, 4); number(b, r.required, 4); number(b, r.returned, 4); identity(b, r.identity);
    if (r.borrow) { Bytes binding; if (r.borrow->handle != r.handle || !encode_file_access_borrow(*r.borrow, binding, error)) return false;
        b[3] = '2'; number(b, binding.size(), 2); b.insert(b.end(), binding.begin(), binding.end()); number(b, r.exit_evidence.size(), 2);
        b.insert(b.end(), r.exit_evidence.begin(), r.exit_evidence.end()); }
    out.swap(b); return true;
}
struct ControlCleanupFileAccessJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    uint64_t resource = 0, sequence = 0, owned = 0;
    std::string object;
    FileAccessPreparation origin;
    FileAccessIntent last;
    FileAccessIdentity identity;
    Bytes preparation, intent, result;
    bool bound = false, attempted = false, prepared = false, retiring = false, pending = false, authorized = false, veto = false, fatal = false, verified = false;
    bool open_known = true, opened = false, statistics = false, user = false, session = false, initialized = false, source_released = true;
    mutable std::mutex mutex;
    struct Call { std::shared_ptr<ControlCleanupBarrierJournal> barrier; std::optional<FileAccessBorrowBinding> binding;
        bool checked = false, active = false, returned = false; Bytes exit; std::shared_ptr<ControlCleanupFileAccessScopeJournal> scope; };
    std::map<uint64_t, Call> calls;
    bool outstanding() const { return std::any_of(calls.begin(), calls.end(), [](const auto& p) { return p.second.active; }); }
    bool snapshot(ControlCleanupResource& out, bool& exists, std::string* error) {
        exists = false; if (journal->requires_reopen() && !journal->reconcile(error)) return false;
        const auto sessions = journal->sessions(); const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context; });
        if (s == sessions.end()) return fail(error, "original access session context disappeared");
        const auto r = std::find_if(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; });
        if (r == s->resources.end()) return true;
        if (r->kind != ControlCleanupResourceKind::FileSource || r->prepared != preparation || r->disposition == ControlCleanupDisposition::Abandoned)
            return fail(error, "access preparation was replaced, abandoned or assigned another scope");
        exists = true; out = *r; return true;
    }
    bool retire(std::string* error) {
        retiring = true; ControlCleanupResource r; bool exists;
        if (!snapshot(r, exists, error)) return false;
        if (!exists) { if (sequence || prepared) return fail(error, "original access preparation disappeared"); if (!bound) verified = true; return true; }
        if (r.disposition == ControlCleanupDisposition::Open && !journal->retire(context.session_id, resource, error)) return false;
        return true;
    }
    bool next(const FileAccessIntent& i) const {
        if (!bound || !prepared || pending || fatal || verified || i.object != object || sequence == UINT64_MAX || i.sequence != sequence + 1 || i.cleanup != retiring) return false;
        switch (i.api) {
        case FileAccessApi::OpenProcess: return !sequence && !origin.supplied && i.handle == 0;
        case FileAccessApi::Duplicate: return !sequence && origin.supplied && i.handle == origin.source;
        case FileAccessApi::Statistics: return sequence == 1 && opened && owned && i.handle == owned;
        case FileAccessApi::User: return sequence == 2 && statistics && owned && i.handle == owned;
        case FileAccessApi::Session: return sequence == 3 && statistics && user && owned && i.handle == owned;
        case FileAccessApi::Revalidate: {
            const auto c = calls.find(i.borrow->call.resource);
            return initialized && owned && i.handle == owned && i.borrow->identity == identity &&
                c != calls.end() && c->second.barrier->reference() == i.borrow->call && !c->second.binding;
        }
        case FileAccessApi::Borrow: case FileAccessApi::ReturnBorrow: {
            const auto c = calls.find(i.borrow->call.resource);
            if (c == calls.end() || !c->second.binding || *c->second.binding != *i.borrow || !owned || i.handle != owned) return false;
            return i.api == FileAccessApi::Borrow ? c->second.checked && !c->second.active && !c->second.returned :
                c->second.active && c->second.barrier->verified() && (!c->second.scope||c->second.scope->verified());
        }
        case FileAccessApi::Close: return open_known && owned && i.handle == owned && !outstanding();
        case FileAccessApi::ReleaseSource: return !owned && origin.supplied && !source_released && i.handle == origin.source;
        } return false;
    }
    void observe(const FileAccessResult& r) {
        switch (r.api) {
        case FileAccessApi::OpenProcess: case FileAccessApi::Duplicate:
            open_known = true; opened = r.values[0] != 0; owned = opened ? r.handle : 0;
            if (opened && owned == origin.source) fatal = true; break;
        case FileAccessApi::Statistics:
            statistics = r.values[0] && r.returned == 56 && r.identity.token && (r.identity.type == 1 || r.identity.type == 2) &&
                (r.identity.type == 1 ? r.identity.impersonation == 0 : r.identity.impersonation <= 3);
            if (statistics) identity = r.identity; break;
        case FileAccessApi::User:
            user = r.executed == 7 && r.values[1] && r.values[2]; if (user) identity.sid = r.identity.sid; break;
        case FileAccessApi::Session:
            session = r.values[0] && r.returned == 4; if (session) identity.session = r.identity.session;
            initialized = statistics && user && session && valid_file_access_identity(identity) &&
                (origin.supplied || (identity.type == 1 && identity.sid == origin.process.sid && identity.session == origin.process.session)); break;
        case FileAccessApi::Close: if (r.values[0]) owned = 0; break;
        case FileAccessApi::ReleaseSource: if (r.values[0]) source_released = true; break;
        case FileAccessApi::Revalidate: {
            auto& c = calls.at(r.borrow->call.resource); auto observed = r.identity; observed.sid = identity.sid; observed.session = identity.session;
            c.checked = r.values[0] && r.returned == 56 && observed == identity; break;
        }
        case FileAccessApi::Borrow: if (r.values[0]) calls.at(r.borrow->call.resource).active = true; break;
        case FileAccessApi::ReturnBorrow: if (r.values[0]) { auto& c = calls.at(r.borrow->call.resource); c.active = false; c.returned = true; c.exit = r.exit_evidence; } break;
        }
    }
};
ControlCleanupFileAccessJournal::ControlCleanupFileAccessJournal(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
ControlCleanupFileAccessJournal::~ControlCleanupFileAccessJournal() = default;
std::shared_ptr<ControlCleanupFileAccessJournal> ControlCleanupFileAccessJournal::allocate(std::shared_ptr<ControlCleanupJournal> journal,
    const ControlCleanupContext& context, uint64_t resource, std::string* error) {
    if (!journal || resource < 64) { fail(error, "access owner requires its original application resource"); return {}; }
    const auto sessions = journal->sessions(); const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context && !s.ended; });
    if (s == sessions.end() || std::none_of(s->resources.begin(), s->resources.end(), [](const auto& r) {
        return r.kind == ControlCleanupResourceKind::FileSource && r.disposition == ControlCleanupDisposition::Open && r.effect_pending &&
            r.effect_sequence == 1 && r.effect_intent == Bytes({'C','S','I','1', static_cast<uint8_t>(ControlCleanupResourceKind::FileSource)});
    }) || std::any_of(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; })) {
        fail(error, "access owner has no live original source application intent"); return {};
    }
    auto p = std::make_unique<Impl>(); p->journal = std::move(journal); p->context = context; p->resource = resource; p->object = generate_control_cleanup_id();
    if (!nonce(p->object)) { fail(error, "access owner nonce is unavailable"); return {}; }
    return std::shared_ptr<ControlCleanupFileAccessJournal>(new ControlCleanupFileAccessJournal(std::move(p)));
}
bool ControlCleanupFileAccessJournal::bind_original() { std::lock_guard lock(impl_->mutex); if (impl_->bound || impl_->attempted || impl_->retiring) return false; impl_->bound = true; return true; }
bool ControlCleanupFileAccessJournal::register_call(const std::shared_ptr<ControlCleanupBarrierJournal>& barrier, std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex);
    if (!barrier || !impl_->bound || !impl_->initialized || impl_->pending || impl_->retiring || impl_->verified || impl_->calls.size() >= 64 ||
        !barrier->belongs_to(impl_->journal, impl_->context, ControlCleanupResourceKind::FileSource) ||
        !barrier->ready_for({impl_->resource, impl_->object, CleanupBarrierMemberKind::Access}) || impl_->calls.contains(barrier->reference().resource))
        return fail(error, "access call is foreign, repeated, closed or lacks original barrier membership");
    ControlCleanupResource r; bool exists; if (!impl_->snapshot(r, exists, error) || !exists) return false;
    const auto reserve = 16 + 4 * (impl_->calls.size() + 1);
    if (r.cleanup_records_remaining < reserve && !impl_->journal->reserve_cleanup(impl_->context.session_id, impl_->resource, reserve, error)) return false;
    impl_->calls.emplace(barrier->reference().resource, Impl::Call{barrier}); return true;
}
bool ControlCleanupFileAccessJournal::register_scope(const std::shared_ptr<ControlCleanupFileAccessScopeJournal>& scope,std::string* error){
    if(error)error->clear();std::lock_guard lock(impl_->mutex);if(!scope||impl_->retiring||impl_->pending||impl_->verified||!scope->belongs_to(impl_->journal,impl_->context))return false;
    const auto& b=scope->binding();const auto c=impl_->calls.find(b.borrow.call.resource);
    if(c==impl_->calls.end()||!c->second.active||!c->second.binding||*c->second.binding!=b.borrow||c->second.scope||
        b.mode!=(impl_->origin.supplied?FileAccessScopeMode::Impersonation:FileAccessScopeMode::Process)||
        (impl_->origin.supplied&&b.borrow.identity.type!=2))return fail(error,"scope cannot replace the original live borrow or token acquisition mode");
    c->second.scope=scope;return true;
}
bool ControlCleanupFileAccessJournal::default_process()const{std::lock_guard lock(impl_->mutex);return impl_->initialized&&!impl_->origin.supplied;}
FileAccessObserver ControlCleanupFileAccessJournal::observer() {
    const auto self = shared_from_this(); FileAccessObserver o; o.object = impl_->object;
    o.prepare_owner = [self](const auto& p) { return self->prepare_owner(p); }; o.prepare = [self](const auto& i) { return self->prepare(i); };
    o.not_submitted = [self](const auto& i) { return self->not_submitted(i); }; o.complete = [self](const auto& r) { return self->complete(r); };
    o.recover_cleanup = [self](auto sequence) { return self->recover_cleanup(sequence); }; return o;
}
bool ControlCleanupFileAccessJournal::prepare_owner(const FileAccessPreparation& p) {
    std::lock_guard lock(impl_->mutex); Bytes b; std::string error;
    if (!impl_->bound || impl_->attempted || impl_->retiring || p.object != impl_->object ||
        p.process != DirectoryProcess{impl_->context.process_id, impl_->context.os_session_id, impl_->context.process_created, impl_->context.store.owner_sid} ||
        !encode_file_access_preparation(p, b, &error)) return false;
    impl_->origin = p; impl_->source_released = !p.supplied; impl_->preparation = std::move(b); impl_->attempted = true;
    impl_->prepared = impl_->journal->prepare_with_cleanup(impl_->context.session_id, impl_->resource, ControlCleanupResourceKind::FileSource, impl_->preparation, 16, &error);
    return impl_->prepared;
}
bool ControlCleanupFileAccessJournal::prepare(const FileAccessIntent& i) {
    std::lock_guard lock(impl_->mutex); Bytes b; std::string error;
    if (!encode_file_access_intent(i, b, &error) || !impl_->next(i)) return false;
    if (i.api == FileAccessApi::Revalidate) impl_->calls.at(i.borrow->call.resource).binding = i.borrow;
    impl_->last = i; impl_->sequence = i.sequence; impl_->intent = std::move(b); impl_->result.clear(); impl_->pending = true; impl_->authorized = impl_->veto = false;
    if (i.api == FileAccessApi::OpenProcess || i.api == FileAccessApi::Duplicate) impl_->open_known = false;
    impl_->authorized = i.cleanup ? impl_->journal->cleanup_intent(impl_->context.session_id, impl_->resource, i.sequence, impl_->intent, &error) :
        impl_->journal->effect_intent(impl_->context.session_id, impl_->resource, i.sequence, impl_->intent, &error); return impl_->authorized;
}
bool ControlCleanupFileAccessJournal::not_submitted(const FileAccessIntent& i) {
    std::lock_guard lock(impl_->mutex); Bytes b;
    if (!impl_->pending || !impl_->result.empty() || i.sequence != impl_->sequence || !encode_file_access_intent(i, b, nullptr) || b != impl_->intent) return false;
    impl_->authorized = false; impl_->veto = true;
    if (i.api == FileAccessApi::OpenProcess || i.api == FileAccessApi::Duplicate) impl_->open_known = true; return true;
}
bool ControlCleanupFileAccessJournal::complete(const FileAccessResult& r) {
    std::lock_guard lock(impl_->mutex); Bytes b; std::string error;
    if (impl_->fatal || !impl_->authorized || impl_->veto || r.sequence != impl_->sequence || r.api != impl_->last.api ||
        ((r.api != FileAccessApi::OpenProcess && r.api != FileAccessApi::Duplicate) && r.handle != impl_->last.handle) || r.borrow != impl_->last.borrow ||
        !encode_file_access_result(r, b, &error)) return false;
    if (r.api == FileAccessApi::Borrow && (r.values[0] != 1 || r.identity != r.borrow->identity)) return false;
    if (r.api == FileAccessApi::ReturnBorrow && (r.values[0] != 1 || r.identity != r.borrow->identity ||
        r.exit_evidence != impl_->calls.at(r.borrow->call.resource).barrier->evidence())) return false;
    if (!impl_->result.empty()) { if (impl_->result != b) { impl_->fatal = true; return false; } }
    else { impl_->result = b; impl_->observe(r); }
    if (impl_->fatal) return false;
    ControlCleanupResource saved; bool exists;
    if (!impl_->snapshot(saved, exists, &error) || !exists || saved.effect_sequence != r.sequence || saved.effect_intent != impl_->intent || saved.effect_not_submitted) return false;
    if (saved.effect_pending) { if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, r.sequence, b, &error)) return false; }
    else if (saved.effect_result != b) { impl_->fatal = true; return false; }
    impl_->pending = false; return true;
}
bool ControlCleanupFileAccessJournal::begin_retirement(std::string* error) { std::lock_guard lock(impl_->mutex); return impl_->retire(error); }
FileAccessRecovery ControlCleanupFileAccessJournal::recover_cleanup(uint64_t sequence) {
    std::lock_guard lock(impl_->mutex); std::string error;
    if (impl_->fatal || sequence != impl_->sequence || !impl_->retire(&error)) return FileAccessRecovery::Blocked;
    ControlCleanupResource r; bool exists; if (!impl_->snapshot(r, exists, &error)) return FileAccessRecovery::Blocked;
    if (!exists) return sequence ? FileAccessRecovery::Blocked : FileAccessRecovery::NoPreparation;
    impl_->prepared = true;
    if (sequence) {
        if (impl_->veto) {
            if (r.effect_sequence == sequence && !r.effect_pending) { if (!r.effect_not_submitted || r.effect_intent != impl_->intent) return FileAccessRecovery::Blocked; }
            else if (!impl_->journal->effect_not_submitted(impl_->context.session_id, impl_->resource, sequence, impl_->intent, &error)) return FileAccessRecovery::Blocked;
        } else {
            if (!impl_->authorized || impl_->result.empty() || r.effect_sequence != sequence || r.effect_intent != impl_->intent || r.effect_not_submitted) return FileAccessRecovery::Blocked;
            if (r.effect_pending) { if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, sequence, impl_->result, &error)) return FileAccessRecovery::Blocked; }
            else if (r.effect_result != impl_->result) return FileAccessRecovery::Blocked;
        }
    } else if (r.effect_sequence || r.effect_pending) return FileAccessRecovery::Blocked;
    impl_->pending = false; return FileAccessRecovery::Retiring;
}
bool ControlCleanupFileAccessJournal::complete_retirement(const FileAccessCleanupStatus& s, std::string* error) {
    std::lock_guard lock(impl_->mutex); if (impl_->verified) return true;
    if (!impl_->bound || !impl_->retiring || impl_->pending || impl_->fatal || !s.complete() || s.object != impl_->object || s.sequence != impl_->sequence ||
        s.handle != impl_->owned || s.identity != impl_->identity || s.open_known != impl_->open_known || s.opened != impl_->opened ||
        s.statistics_known != impl_->statistics || s.user_known != impl_->user || s.session_known != impl_->session || s.initialized != impl_->initialized || impl_->outstanding())
        return fail(error, "access cleanup has no exact original token/call/identity closure proof");
    ControlCleanupResource r; bool exists; if (!impl_->snapshot(r, exists, error)) return false;
    if (!exists) { if (impl_->sequence || impl_->prepared) return fail(error, "original access resource disappeared"); impl_->verified = true; return true; }
    if (!impl_->source_released || impl_->owned || !impl_->open_known || r.effect_pending || r.effect_sequence != impl_->sequence) return false;
    Bytes proof{'C','A','T','1'}; text(proof, impl_->object); hash(proof, impl_->preparation); number(proof, impl_->sequence); number(proof, impl_->opened, 1);
    number(proof, impl_->statistics, 1); number(proof, impl_->user, 1); number(proof, impl_->session, 1); number(proof, impl_->initialized, 1); identity(proof, impl_->identity);
    number(proof, impl_->source_released, 1); hash(proof, impl_->intent); hash(proof, impl_->result);
    if (!impl_->calls.empty()) { proof[3] = '2'; number(proof, impl_->calls.size(), 2);
        for (const auto& [id, c] : impl_->calls) { number(proof, id); text(proof, c.barrier->reference().object);
            Bytes binding; if (c.binding && !encode_file_access_borrow(*c.binding, binding, error)) return false;
            hash(proof, binding); number(proof, c.checked, 1); number(proof, c.returned, 1); hash(proof, c.exit); }
    }
    const auto scopes=std::count_if(impl_->calls.begin(),impl_->calls.end(),[](const auto& p){return bool(p.second.scope);});
    if(scopes){proof[3]='3';number(proof,scopes,2);for(const auto& [id,c]:impl_->calls)if(c.scope){
        if(!c.scope->verified())return false;number(proof,id);number(proof,c.scope->resource_id());text(proof,c.scope->object_id());hash(proof,c.scope->evidence());}}
    if (r.disposition == ControlCleanupDisposition::Verified) { if (r.retirement_evidence != proof) return fail(error, "original access terminal proof changed"); }
    else if (!impl_->journal->verify(impl_->context.session_id, impl_->resource, proof, error)) return false;
    impl_->verified = true; return true;
}
bool ControlCleanupFileAccessJournal::retire_unused(std::string* error) { std::lock_guard lock(impl_->mutex); if (impl_->bound || impl_->attempted || impl_->sequence) return false; return impl_->retire(error) && impl_->verified; }
bool ControlCleanupFileAccessJournal::verified() const { std::lock_guard lock(impl_->mutex); return impl_->verified; }
const std::string& ControlCleanupFileAccessJournal::object_id() const { return impl_->object; }
uint64_t ControlCleanupFileAccessJournal::resource_id() const { return impl_->resource; }
} // namespace chast
