#include "chast/control_cleanup_file_access_scope.h"
#include "chast/control_cleanup_file_access.h"
#include <algorithm>
#include <mutex>
#include <openssl/sha.h>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
using Api = FileAccessScopeApi;
bool fail(std::string* e, const char* s) { if (e) *e = s; return false; }
void number(Bytes& b, uint64_t v, unsigned w = 8) { for (unsigned n = 0; n < w; ++n) b.push_back(static_cast<uint8_t>(v >> (8*n))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 2); b.insert(b.end(), s.begin(), s.end()); }
void hash(Bytes& b, const Bytes& v) { std::array<uint8_t,32> h{}; SHA256(v.data(), v.size(), h.data()); b.insert(b.end(),h.begin(),h.end()); }
void identity(Bytes& b,const FileAccessIdentity& i){number(b,i.token);number(b,i.authentication);number(b,i.modified);number(b,static_cast<uint64_t>(i.expires));
    number(b,i.type,4);number(b,i.impersonation,4);number(b,i.groups,4);number(b,i.privileges,4);number(b,i.session,4);text(b,i.sid);}
bool nonce(const std::string& s) { return s.size()==32 && std::all_of(s.begin(),s.end(),[](char c){return c>='0'&&c<='9'||c>='a'&&c<='f';}); }
bool handle_ok(uint64_t h) { return h && h!=UINT64_MAX; }
bool thread_ok(const FileAccessThread& t) { return t.id && t.created && t.process.pid && t.process.created && !t.process.sid.empty() && t.process.sid.size()<=512; }
void thread(Bytes& b, const FileAccessThread& t) { number(b,t.process.pid,4); number(b,t.process.session,4); number(b,t.process.created); text(b,t.process.sid); number(b,t.id,4); number(b,t.created); }
bool query(Api a) { return a>=Api::PreviousStatistics && a<=Api::TargetStatistics; }
FileAccessApi query_api(Api a) { return a==Api::PreviousUser?FileAccessApi::User:a==Api::PreviousSession?FileAccessApi::Session:FileAccessApi::Statistics; }
bool stats_equal(FileAccessIdentity actual, const FileAccessIdentity& expected) { actual.sid=expected.sid; actual.session=expected.session; return actual==expected; }
bool restored(const FileAccessRestorePreparation& p, const FileAccessScopeResult& r) {
    return r.values[0] || (p.no_token ? (r.executed&2) && !r.values[1] && r.errors[1]==1008 :
        (r.executed&4) && r.values[2] && r.query.returned==56 && r.query.identity.token==p.identity.token);
}
}
bool encode_file_access_scope_preparation(const FileAccessScopePreparation& p, Bytes& out, std::string* error) {
    out.clear(); if (error) error->clear(); Bytes borrow;
    if (p.binding.resource<64 || p.binding.restore_resource<64 || p.binding.resource==p.binding.restore_resource ||
        p.binding.resource==p.binding.borrow.call.resource || p.binding.restore_resource==p.binding.borrow.call.resource ||
        !nonce(p.binding.object)||!nonce(p.binding.restore_object)||p.binding.object==p.binding.restore_object || !thread_ok(p.thread) ||
        (p.binding.mode!=FileAccessScopeMode::Process && p.binding.mode!=FileAccessScopeMode::Impersonation) ||
        !encode_file_access_borrow(p.binding.borrow,borrow,error)) return fail(error,"scope preparation lacks its original thread/token/call identities");
    Bytes b{'C','X','S','1'}; number(b,p.binding.resource); text(b,p.binding.object); number(b,p.binding.restore_resource); text(b,p.binding.restore_object);
    number(b,static_cast<uint8_t>(p.binding.mode),1); number(b,borrow.size(),2); b.insert(b.end(),borrow.begin(),borrow.end()); thread(b,p.thread); out.swap(b); return true;
}
bool encode_file_access_scope_intent(const FileAccessScopeIntent& i, Bytes& out, std::string* error) {
    out.clear(); if (error) error->clear();
    if (!nonce(i.object)||!i.sequence||!thread_ok(i.thread)||i.api<Api::OpenPrevious||i.api>Api::Restore ||
        (i.api==Api::OpenPrevious?i.handle!=0:(i.api==Api::Call||i.api==Api::Restore?i.handle==UINT64_MAX:!handle_ok(i.handle))) ||
        (i.api!=Api::Restore && i.cleanup!=(i.api==Api::ClosePrevious||i.api==Api::CloseVerification)))
        return fail(error,"scope intent has no exact original API/thread/handle classification");
    Bytes b{'C','X','I','1'}; text(b,i.object); number(b,i.sequence); number(b,static_cast<uint8_t>(i.api),1); number(b,i.handle); number(b,i.cleanup,1); thread(b,i.thread); out.swap(b); return true;
}
bool encode_file_access_scope_result(const FileAccessScopeResult& r, Bytes& out, std::string* error) {
    out.clear(); if (error) error->clear(); Bytes q;
    if (!r.sequence||r.api<Api::OpenPrevious||r.api>Api::Restore||r.detail.size()>1024||r.detail.find('\0')!=std::string::npos||(r.no_change&&r.api!=Api::SetTarget))
        return fail(error,"scope result is outside original return bounds");
    if (query(r.api)) {
        if (r.executed || !handle_ok(r.handle)||r.query.sequence!=r.sequence||r.query.handle!=r.handle||r.query.api!=query_api(r.api)||
            !encode_file_access_result(r.query,q,error)) return false;
    } else if (r.api==Api::SetTarget && r.no_change) {
        if (r.executed) return fail(error,"no-change scope claims an executed token mutation");
    } else if (r.api==Api::Restore) {
        if (r.no_change || (r.executed!=3 && r.executed!=15) || (r.values[1]? !handle_ok(r.verification):r.verification!=0) ||
            (r.executed==15 && (!r.values[1] || r.query.handle!=r.verification || r.query.sequence!=r.sequence ||
            r.query.api!=FileAccessApi::Statistics || !encode_file_access_result(r.query,q,error)))) return fail(error,"restore has no original mutation/query/close execution chain");
    } else if (r.executed!=1) return fail(error,"scope return has no actual original execution");
    for(unsigned n=0;n<4;++n) if ((!(r.executed&(1u<<n))&&(r.values[n]||r.errors[n])) || (r.values[n]&&r.errors[n]))
        return fail(error,"scope result claims unexecuted or contradictory native returns");
    if (r.api==Api::OpenPrevious ? (r.values[0]?!handle_ok(r.handle):r.handle!=0) :
        (r.api!=Api::Restore&&r.api!=Api::Call&&!handle_ok(r.handle))) return fail(error,"scope return changed its owned handle");
    Bytes b{'C','X','R','1'}; number(b,r.sequence); number(b,static_cast<uint8_t>(r.api),1); number(b,r.handle); number(b,r.verification); number(b,r.executed,1); number(b,r.no_change,1);
    for(auto v:r.values)number(b,v,4);for(auto e:r.errors)number(b,e,4); number(b,q.size(),2); b.insert(b.end(),q.begin(),q.end()); text(b,r.detail); out.swap(b); return true;
}
struct ControlCleanupFileAccessScopeJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    FileAccessScopeBinding binding;
    FileAccessScopePreparation origin;
    FileAccessRestorePreparation restore_origin;
    Bytes preparation, restore_preparation, terminal, target_intent, target_result, set_intent, set_result, call_intent, call_result;
    struct Pending { uint64_t sequence=0; FileAccessScopeIntent last; Bytes intent,result; bool pending=false,authorized=false,veto=false; } ordinary, restore;
    FileAccessScopeStatus actual;
    bool bound=false,attempted=false,retiring=false,done=false,fatal=false,statistics=false,user=false,session=false,restore_attempted=false;
    mutable std::mutex mutex;
    bool snapshot(uint64_t id,const Bytes& expected,ControlCleanupResource& out,bool& exists,std::string* error) {
        exists=false; if(journal->requires_reopen()&&!journal->reconcile(error))return false;
        auto sessions=journal->sessions();auto s=std::find_if(sessions.begin(),sessions.end(),[&](const auto& s){return s.context==context;});
        if(s==sessions.end())return fail(error,"original scope session disappeared");
        auto r=std::find_if(s->resources.begin(),s->resources.end(),[&](const auto& r){return r.id==id;});if(r==s->resources.end())return true;
        if(r->kind!=ControlCleanupResourceKind::FileSource||r->prepared!=expected||r->disposition==ControlCleanupDisposition::Abandoned)return fail(error,"original scope preparation was replaced or abandoned");
        exists=true;out=*r;return true;
    }
    bool retire(uint64_t id,const Bytes& expected,std::string* error) {
        ControlCleanupResource r;bool exists;if(!snapshot(id,expected,r,exists,error))return false;
        return !exists||r.disposition!=ControlCleanupDisposition::Open||journal->retire(context.session_id,id,error);
    }
    bool settle(Pending& p,uint64_t id,const Bytes& expected,std::string* error) {
        if(!p.sequence)return true;ControlCleanupResource r;bool exists;if(!snapshot(id,expected,r,exists,error)||!exists)return false;
        if(p.veto) {
            if(r.effect_sequence==p.sequence&&!r.effect_pending) {if(!r.effect_not_submitted||r.effect_intent!=p.intent)return false;}
            else if(!journal->effect_not_submitted(context.session_id,id,p.sequence,p.intent,error))return false;
        } else {
            if(!p.authorized||p.result.empty()||r.effect_sequence!=p.sequence||r.effect_intent!=p.intent||r.effect_not_submitted)return false;
            if(r.effect_pending){if(!journal->effect_result(context.session_id,id,p.sequence,p.result,error))return false;}
            else if(r.effect_result!=p.result)return false;
        }p.pending=false;return true;
    }
    bool save(Pending& p,uint64_t id,const Bytes& expected,const FileAccessScopeResult& r,std::string* error) {
        Bytes b;if(fatal||!p.authorized||p.veto||r.api!=p.last.api||r.sequence!=p.sequence||
            (r.api!=Api::OpenPrevious&&r.handle!=p.last.handle)||!encode_file_access_scope_result(r,b,error))return false;
        if(!p.result.empty()){if(p.result!=b){fatal=true;return false;}}
        else {p.result=b;observe(r);if(r.api==Api::TargetStatistics)target_result=b;if(r.api==Api::SetTarget)set_result=b;if(r.api==Api::Call)call_result=b;}
        return settle(p,id,expected,error);
    }
    void observe(const FileAccessScopeResult& r) {
        switch(r.api) {
        case Api::OpenPrevious:actual.previous_known=r.values[0]||r.errors[0]==1008;actual.no_token=!r.values[0]&&r.errors[0]==1008;actual.previous=r.values[0]?r.handle:0;break;
        case Api::PreviousStatistics:statistics=r.query.values[0]&&r.query.returned==56&&r.query.identity.type==2;if(statistics)actual.previous_identity=r.query.identity;break;
        case Api::PreviousUser:user=r.query.executed==7&&r.query.values[1]&&r.query.values[2];if(user)actual.previous_identity.sid=r.query.identity.sid;break;
        case Api::PreviousSession:session=r.query.values[0]&&r.query.returned==4;if(session)actual.previous_identity.session=r.query.identity.session;break;
        case Api::TargetStatistics:actual.target_checked=r.query.values[0]&&r.query.returned==56&&stats_equal(r.query.identity,binding.borrow.identity);break;
        case Api::SetTarget:actual.started=r.no_change||r.values[0];break;
        case Api::Call:actual.callback_entered=actual.callback_exited=true;actual.callback_succeeded=r.values[0]!=0;break;
        case Api::Restore:actual.restored=restored(restore_origin,r);actual.restoration_verified=restore_origin.no_token?!r.values[1]&&r.errors[1]==1008:
            (r.executed&4)&&r.values[2]&&r.query.returned==56&&stats_equal(r.query.identity,restore_origin.identity);
            actual.verification=r.values[1]&&!r.values[3]?r.verification:0;break;
        case Api::ClosePrevious:if(r.values[0])actual.previous=0;break;
        case Api::CloseVerification:if(r.values[0])actual.verification=0;break;
        }
    }
    bool next(const FileAccessScopeIntent& i) const {
        if(!bound||!attempted||done||fatal||ordinary.pending||i.object!=binding.object||i.sequence!=ordinary.sequence+1||i.thread!=origin.thread||i.cleanup!=retiring)return false;
        const bool previous_ready=actual.no_token||(statistics&&user&&session&&valid_file_access_identity(actual.previous_identity));
        switch(i.api) {
        case Api::OpenPrevious:return !ordinary.sequence&&i.handle==0;
        case Api::PreviousStatistics:return ordinary.last.api==Api::OpenPrevious&&actual.previous&&i.handle==actual.previous;
        case Api::PreviousUser:return ordinary.last.api==Api::PreviousStatistics&&statistics&&i.handle==actual.previous;
        case Api::PreviousSession:return ordinary.last.api==Api::PreviousUser&&user&&i.handle==actual.previous;
        case Api::TargetStatistics:return previous_ready&&!actual.target_checked&&i.handle==binding.borrow.handle;
        case Api::SetTarget:return actual.target_checked&&restore.authorized&&restore.pending&&i.handle==binding.borrow.handle&&
            (binding.mode==FileAccessScopeMode::Impersonation||actual.no_token);
        case Api::Call:return actual.started&&!actual.callback_entered&&!restore.result.size()&&i.handle==binding.borrow.handle;
        case Api::ClosePrevious:return i.handle==actual.previous&&actual.previous&&(!actual.started||actual.restored);
        case Api::CloseVerification:return i.handle==actual.verification&&actual.verification&&actual.restored;
        default:return false;
        }
    }
};
ControlCleanupFileAccessScopeJournal::ControlCleanupFileAccessScopeJournal(std::unique_ptr<Impl> p):impl_(std::move(p)){}
ControlCleanupFileAccessScopeJournal::~ControlCleanupFileAccessScopeJournal()=default;
std::shared_ptr<ControlCleanupFileAccessScopeJournal> ControlCleanupFileAccessScopeJournal::allocate(std::shared_ptr<ControlCleanupJournal> j,
    const ControlCleanupContext& c,FileAccessScopeBinding b,std::string* error) {
    if(error)error->clear(); if(!j||b.resource<64||b.restore_resource<64||b.resource==b.restore_resource)return {};
    b.object=generate_control_cleanup_id();b.restore_object=generate_control_cleanup_id();Bytes encoded;
    FileAccessScopePreparation probe{b,{{c.process_id,c.os_session_id,c.process_created,c.store.owner_sid},1,1}};
    if(!encode_file_access_scope_preparation(probe,encoded,error))return {};
    const auto sessions=j->sessions();auto s=std::find_if(sessions.begin(),sessions.end(),[&](const auto& s){return s.context==c&&!s.ended;});
    if(s==sessions.end()||std::any_of(s->resources.begin(),s->resources.end(),[&](const auto& r){return r.id==b.resource||r.id==b.restore_resource;}))return {};
    auto p=std::make_unique<Impl>();p->journal=std::move(j);p->context=c;p->binding=std::move(b);return std::shared_ptr<ControlCleanupFileAccessScopeJournal>(new ControlCleanupFileAccessScopeJournal(std::move(p)));
}
bool ControlCleanupFileAccessScopeJournal::bind_original(){std::lock_guard lock(impl_->mutex);if(impl_->bound||impl_->attempted||impl_->retiring)return false;impl_->bound=true;return true;}
FileAccessScopeObserver ControlCleanupFileAccessScopeJournal::observer(){auto self=shared_from_this();FileAccessScopeObserver o;o.binding=impl_->binding;
    o.prepare_owner=[self](const auto& p){return self->prepare_owner(p);};o.prepare=[self](const auto& i){return self->prepare(i);};o.not_submitted=[self](const auto& i){return self->not_submitted(i);};o.complete=[self](const auto& r){return self->complete(r);};
    o.prepare_restore=[self](const auto& p,const auto& i){return self->prepare_restore(p,i);};o.complete_restore=[self](const auto& r){return self->complete_restore(r);};o.recover_cleanup=[self]{return self->recover_cleanup();};return o;}
bool ControlCleanupFileAccessScopeJournal::prepare_owner(const FileAccessScopePreparation& p){std::lock_guard lock(impl_->mutex);Bytes b;std::string error;
    if(!impl_->bound||impl_->attempted||impl_->retiring||p.binding!=impl_->binding||p.thread.process!=DirectoryProcess{impl_->context.process_id,impl_->context.os_session_id,impl_->context.process_created,impl_->context.store.owner_sid}||!encode_file_access_scope_preparation(p,b,&error))return false;
    impl_->origin=p;impl_->preparation=std::move(b);impl_->attempted=true;return impl_->journal->prepare_with_cleanup(impl_->context.session_id,impl_->binding.resource,ControlCleanupResourceKind::FileSource,impl_->preparation,16,&error);}
bool ControlCleanupFileAccessScopeJournal::prepare(const FileAccessScopeIntent& i){std::lock_guard lock(impl_->mutex);Bytes b;std::string error;
    if(!encode_file_access_scope_intent(i,b,&error)||!impl_->next(i))return false;auto& p=impl_->ordinary;p.last=i;p.sequence=i.sequence;p.intent=std::move(b);p.result.clear();p.pending=true;p.authorized=p.veto=false;
    if(i.api==Api::TargetStatistics)impl_->target_intent=p.intent;if(i.api==Api::SetTarget)impl_->set_intent=p.intent;if(i.api==Api::Call)impl_->call_intent=p.intent;
    p.authorized=i.cleanup?impl_->journal->cleanup_intent(impl_->context.session_id,impl_->binding.resource,i.sequence,p.intent,&error):impl_->journal->effect_intent(impl_->context.session_id,impl_->binding.resource,i.sequence,p.intent,&error);return p.authorized;}
bool ControlCleanupFileAccessScopeJournal::not_submitted(const FileAccessScopeIntent& i){std::lock_guard lock(impl_->mutex);auto& p=impl_->ordinary;if(!p.pending||p.last!=i||!p.result.empty())return false;p.authorized=false;p.veto=true;return true;}
bool ControlCleanupFileAccessScopeJournal::complete(const FileAccessScopeResult& r){std::lock_guard lock(impl_->mutex);std::string error;
    if(r.api==Api::OpenPrevious&&r.values[0]&&r.handle==impl_->binding.borrow.handle)return false;
    if(r.api==Api::SetTarget&&r.no_change&&(impl_->binding.mode!=FileAccessScopeMode::Process||!impl_->actual.no_token))return false;
    return impl_->save(impl_->ordinary,impl_->binding.resource,impl_->preparation,r,&error);}
bool ControlCleanupFileAccessScopeJournal::prepare_restore(const FileAccessRestorePreparation& origin,const FileAccessScopeIntent& i){std::lock_guard lock(impl_->mutex);Bytes scope,intent;std::string error;
    if(!impl_->bound||impl_->retiring||impl_->restore_attempted||!impl_->actual.target_checked||origin.scope!=impl_->origin||origin.previous!=impl_->actual.previous||origin.no_token!=impl_->actual.no_token||origin.identity!=impl_->actual.previous_identity||
        i.object!=impl_->binding.restore_object||i.sequence!=1||i.api!=Api::Restore||i.cleanup||i.thread!=impl_->origin.thread||i.handle!=origin.previous||!encode_file_access_scope_preparation(origin.scope,scope,&error)||!encode_file_access_scope_intent(i,intent,&error))return false;
    impl_->restore_origin=origin;impl_->restore_attempted=true;Bytes b{'C','X','P','1'};hash(b,scope);number(b,origin.previous);number(b,origin.no_token,1);
    identity(b,origin.identity);impl_->restore_preparation=std::move(b);
    auto& p=impl_->restore;p.last=i;p.sequence=1;p.intent=std::move(intent);p.pending=true;p.authorized=false;p.veto=true;
    if(!impl_->journal->prepare_with_cleanup(impl_->context.session_id,impl_->binding.restore_resource,ControlCleanupResourceKind::FileSource,impl_->restore_preparation,8,&error))return false;
    p.authorized=impl_->journal->effect_intent(impl_->context.session_id,impl_->binding.restore_resource,1,p.intent,&error);p.veto=!p.authorized;return p.authorized;}
bool ControlCleanupFileAccessScopeJournal::complete_restore(const FileAccessScopeResult& r){std::lock_guard lock(impl_->mutex);std::string error;
    if(r.values[1]&&(r.verification==r.handle||r.verification==impl_->binding.borrow.handle))return false;
    return impl_->save(impl_->restore,impl_->binding.restore_resource,impl_->restore_preparation,r,&error);}
bool ControlCleanupFileAccessScopeJournal::begin_retirement(std::string* error){std::lock_guard lock(impl_->mutex);impl_->retiring=true;return impl_->retire(impl_->binding.resource,impl_->preparation,error)&&impl_->retire(impl_->binding.restore_resource,impl_->restore_preparation,error);}
bool ControlCleanupFileAccessScopeJournal::recover_cleanup(){std::lock_guard lock(impl_->mutex);std::string error;impl_->retiring=true;
    if(impl_->fatal||!impl_->retire(impl_->binding.resource,impl_->preparation,&error)||!impl_->retire(impl_->binding.restore_resource,impl_->restore_preparation,&error)||!impl_->settle(impl_->ordinary,impl_->binding.resource,impl_->preparation,&error))return false;
    ControlCleanupResource r;bool exists;if(!impl_->snapshot(impl_->binding.restore_resource,impl_->restore_preparation,r,exists,&error))return false;
    if(!exists){if(!impl_->restore.veto&&impl_->restore.sequence)return false;impl_->restore.pending=false;return true;}
    return impl_->settle(impl_->restore,impl_->binding.restore_resource,impl_->restore_preparation,&error);}
bool ControlCleanupFileAccessScopeJournal::complete_retirement(const FileAccessScopeStatus& s,std::string* error){std::lock_guard lock(impl_->mutex);if(impl_->done)return true;
    const auto& a=impl_->actual;
    if(!impl_->bound||!impl_->retiring||impl_->fatal||impl_->ordinary.pending||impl_->restore.pending||!s.complete()||s.object!=impl_->binding.object||s.sequence!=impl_->ordinary.sequence||s.previous!=a.previous||s.verification!=a.verification||
        s.previous_known!=a.previous_known||s.no_token!=a.no_token||s.previous_identity!=a.previous_identity||s.target_checked!=a.target_checked||s.started!=a.started||s.restored!=a.restored||s.restoration_verified!=a.restoration_verified||
        (s.run_succeeded&&(!a.callback_succeeded||!a.restoration_verified))||s.callback_entered!=a.callback_entered||s.callback_exited!=a.callback_exited||s.callback_succeeded!=a.callback_succeeded)return fail(error,"scope retirement lacks the exact original thread/call/restoration/handle proof");
    ControlCleanupResource r;bool exists;if(!impl_->snapshot(impl_->binding.restore_resource,impl_->restore_preparation,r,exists,error))return false;
    Bytes restore{'C','X','C','1'};hash(restore,impl_->restore_preparation);hash(restore,impl_->restore.intent);hash(restore,impl_->restore.result);number(restore,a.restored,1);
    if(exists){if(r.disposition==ControlCleanupDisposition::Verified){if(r.retirement_evidence!=restore)return false;}else if(!impl_->journal->verify(impl_->context.session_id,impl_->binding.restore_resource,restore,error))return false;}
    else if(!impl_->restore.veto&&impl_->restore.sequence)return false;
    if(!impl_->snapshot(impl_->binding.resource,impl_->preparation,r,exists,error))return false;
    Bytes proof{'C','X','T','1'};text(proof,impl_->binding.object);hash(proof,impl_->preparation);number(proof,impl_->ordinary.sequence);number(proof,s.thread_exited,1);
    number(proof,a.started,1);number(proof,a.callback_entered,1);number(proof,a.callback_exited,1);number(proof,a.callback_succeeded,1);number(proof,a.restored,1);hash(proof,restore);hash(proof,impl_->ordinary.intent);hash(proof,impl_->ordinary.result);
    hash(proof,impl_->target_intent);hash(proof,impl_->target_result);hash(proof,impl_->set_intent);hash(proof,impl_->set_result);hash(proof,impl_->call_intent);hash(proof,impl_->call_result);
    number(proof,a.restoration_verified,1);number(proof,s.run_succeeded,1);
    if(exists){if(r.disposition==ControlCleanupDisposition::Verified){if(r.retirement_evidence!=proof)return false;}else if(!impl_->journal->verify(impl_->context.session_id,impl_->binding.resource,proof,error))return false;}
    else if(impl_->ordinary.sequence)return false;
    impl_->terminal=std::move(proof);impl_->done=true;return true;}
bool ControlCleanupFileAccessScopeJournal::retire_unused(std::string* error){std::lock_guard lock(impl_->mutex);if(impl_->bound||impl_->attempted)return false;impl_->retiring=true;ControlCleanupResource r;bool exists;
    if(!impl_->snapshot(impl_->binding.resource,impl_->preparation,r,exists,error)||exists)return false;impl_->done=true;return true;}
bool ControlCleanupFileAccessScopeJournal::verified()const{std::lock_guard lock(impl_->mutex);return impl_->done;}
bool ControlCleanupFileAccessScopeJournal::belongs_to(const std::shared_ptr<ControlCleanupJournal>& j,const ControlCleanupContext& c)const{return impl_->journal==j&&impl_->context==c;}
const FileAccessScopeBinding& ControlCleanupFileAccessScopeJournal::binding()const{return impl_->binding;}
uint64_t ControlCleanupFileAccessScopeJournal::resource_id()const{return impl_->binding.resource;}
const std::string& ControlCleanupFileAccessScopeJournal::object_id()const{return impl_->binding.object;}
std::vector<uint8_t> ControlCleanupFileAccessScopeJournal::evidence()const{std::lock_guard lock(impl_->mutex);return impl_->done?impl_->terminal:Bytes{};}
} // namespace chast
