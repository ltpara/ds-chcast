#define NOMINMAX
#include <windows.h>
#include "chast/control_cleanup_file_access_scope.h"
#include "chast/control_cleanup_file_access.h"
#include "file_access_query.h"
#include <atomic>
#include <mutex>

namespace chast {
namespace {
using Api=FileAccessScopeApi;
HANDLE handle(uint64_t h){return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h));}
uint64_t bits(HANDLE h){return reinterpret_cast<uintptr_t>(h);}
bool current_thread(const FileAccessThread& t){FILETIME created{},exited{},kernel{},user{};
    return t.process.pid==GetCurrentProcessId()&&t.id==GetCurrentThreadId()&&GetThreadTimes(GetCurrentThread(),&created,&exited,&kernel,&user)&&
        t.created==((static_cast<uint64_t>(created.dwHighDateTime)<<32)|created.dwLowDateTime);}
bool stats_equal(FileAccessIdentity actual,const FileAccessIdentity& expected){actual.sid=expected.sid;actual.session=expected.session;return actual==expected;}
} // namespace
namespace detail {
class FileAccessScope final:public IObservedFileAccessScope,public std::enable_shared_from_this<FileAccessScope>{
    std::shared_ptr<IOriginalFileAccessBorrow> borrow_;
    FileAccessScopeObserver observer_;
    FileAccessScopeApiProvider api_;
    FileAccessScopePreparation preparation_;
    FileAccessRestorePreparation restore_preparation_;
    FileAccessScopeIntent intent_,restore_intent_;
    FileAccessScopeResult result_,restore_result_;
    FileAccessIdentity previous_identity_;
    uint64_t sequence_=0,previous_=0,verification_=0;
    std::atomic<bool> closed_{false},active_{false};
    bool initialized_=false,prepared_=false,pending_=false,authorized_=false,veto_=false,fatal_=false;
    bool previous_known_=false,no_token_=false,statistics_=false,user_=false,session_=false,target_checked_=false;
    bool run_attempted_=false,started_=false,callback_entered_=false,callback_exited_=false,callback_succeeded_=false;
    bool restore_attempted_=false,restore_authorized_=false,restore_pending_=false,restored_=false,thread_exited_=false;
    bool restoration_verified_=false,run_succeeded_=false;
    std::string error_;
    mutable std::mutex mutex_;
    FileAccessScopeStatus status_locked()const{FileAccessScopeStatus s;s.object=observer_.binding.object;s.observed=true;s.sequence=sequence_;s.ordinary_closed=closed_;
        s.effects_known=!pending_&&!restore_pending_&&!fatal_;s.previous=previous_;s.verification=verification_;s.previous_known=previous_known_;s.no_token=no_token_;
        s.previous_identity=previous_identity_;s.target_checked=target_checked_;s.started=started_;s.callback_entered=callback_entered_;s.callback_exited=callback_exited_;s.callback_succeeded=callback_succeeded_;
        s.restored=restored_;s.restoration_verified=restoration_verified_;s.run_succeeded=run_succeeded_;s.thread_exited=thread_exited_;s.previous_closed=!previous_;s.verification_closed=!verification_;s.error=error_;return s;}
    FileAccessScopeResult native(const FileAccessScopeIntent& i){
        if(api_)if(auto r=api_(i))return *r;
        FileAccessScopeResult r;r.sequence=i.sequence;r.handle=i.handle;r.api=i.api;
        if(i.api>=Api::PreviousStatistics&&i.api<=Api::TargetStatistics){const auto a=i.api==Api::PreviousUser?FileAccessApi::User:i.api==Api::PreviousSession?FileAccessApi::Session:FileAccessApi::Statistics;
            r.query=detail::query_original_access({observer_.binding.object,i.sequence,i.handle,a,false});return r;}
        r.executed=1;
        switch(i.api){
        case Api::OpenPrevious:{HANDLE h=nullptr;r.values[0]=OpenThreadToken(GetCurrentThread(),TOKEN_QUERY|TOKEN_IMPERSONATE,TRUE,&h);r.errors[0]=r.values[0]?0:GetLastError();r.handle=r.values[0]?bits(h):0;break;}
        case Api::SetTarget:
            if(observer_.binding.mode==FileAccessScopeMode::Process){r.no_change=true;r.executed=0;}
            else{r.values[0]=SetThreadToken(nullptr,handle(i.handle));r.errors[0]=r.values[0]?0:GetLastError();}break;
        case Api::ClosePrevious:case Api::CloseVerification:r.values[0]=CloseHandle(handle(i.handle));r.errors[0]=r.values[0]?0:GetLastError();break;
        case Api::Restore:{
            // This whole fixed restore/query/close chain was acknowledged on a
            // separate resource before SetTarget or the callback was allowed.
            r.values[0]=SetThreadToken(nullptr,handle(i.handle));r.errors[0]=r.values[0]?0:GetLastError();
            HANDLE verification=nullptr;r.executed=3;r.values[1]=OpenThreadToken(GetCurrentThread(),TOKEN_QUERY,TRUE,&verification);r.errors[1]=r.values[1]?0:GetLastError();
            if(r.values[1]){r.verification=bits(verification);r.query=detail::query_original_access({observer_.binding.object,i.sequence,r.verification,FileAccessApi::Statistics,false});
                r.executed=15;r.values[2]=r.query.values[0];r.errors[2]=r.query.errors[0];r.values[3]=CloseHandle(verification);r.errors[3]=r.values[3]?0:GetLastError();}break;}
        default:break;
        }return r;
    }
    bool restore_verified(const FileAccessScopeResult& r)const{return no_token_?!r.values[1]&&r.errors[1]==ERROR_NO_TOKEN:
        (r.executed&4)&&r.values[2]&&r.query.returned==sizeof(TOKEN_STATISTICS)&&stats_equal(r.query.identity,previous_identity_);}
    void apply(const FileAccessScopeResult& r){
        switch(r.api){
        case Api::OpenPrevious:previous_known_=r.values[0]||r.errors[0]==ERROR_NO_TOKEN;no_token_=!r.values[0]&&r.errors[0]==ERROR_NO_TOKEN;previous_=r.values[0]?r.handle:0;break;
        case Api::PreviousStatistics:statistics_=r.query.values[0]&&r.query.returned==sizeof(TOKEN_STATISTICS)&&r.query.identity.type==TokenImpersonation;if(statistics_)previous_identity_=r.query.identity;break;
        case Api::PreviousUser:user_=r.query.executed==7&&r.query.values[1]&&r.query.values[2];if(user_)previous_identity_.sid=r.query.identity.sid;break;
        case Api::PreviousSession:session_=r.query.values[0]&&r.query.returned==sizeof(DWORD);if(session_)previous_identity_.session=r.query.identity.session;break;
        case Api::TargetStatistics:target_checked_=r.query.values[0]&&r.query.returned==sizeof(TOKEN_STATISTICS)&&stats_equal(r.query.identity,observer_.binding.borrow.identity);break;
        case Api::SetTarget:started_=r.no_change||r.values[0];break;
        case Api::Call:callback_entered_=callback_exited_=true;callback_succeeded_=r.values[0]!=0;break;
        case Api::Restore:restored_=r.values[0]||(no_token_?!r.values[1]&&r.errors[1]==ERROR_NO_TOKEN:
                (r.executed&4)&&r.values[2]&&r.query.returned==sizeof(TOKEN_STATISTICS)&&r.query.identity.token==previous_identity_.token);
            restoration_verified_=restore_verified(r);verification_=r.values[1]&&!r.values[3]?r.verification:0;break;
        case Api::ClosePrevious:if(r.values[0])previous_=0;break;
        case Api::CloseVerification:if(r.values[0])verification_=0;break;
        }
    }
    bool perform(Api api,bool cleanup,uint64_t h,const std::function<bool(const FileAccessScopeUse&,std::string*)>& call={},const FileAccessScopeUse* use=nullptr){
        if(pending_||fatal_||sequence_==UINT64_MAX||(!cleanup&&closed_))return false;
        intent_={observer_.binding.object,++sequence_,h,api,cleanup,preparation_.thread};pending_=true;authorized_=veto_=false;result_={};
        try{authorized_=observer_.prepare(intent_);}catch(...){}
        if(!authorized_){try{veto_=observer_.not_submitted(intent_);}catch(...){}closed_=true;error_="original scope API was not submitted";return false;}
        if(!cleanup&&(closed_||!borrow_->ready())){try{veto_=observer_.not_submitted(intent_);}catch(...){}authorized_=false;closed_=true;error_="original scope admission closed before its API ran";return false;}
        if(api==Api::Call){result_.sequence=sequence_;result_.handle=h;result_.api=api;result_.executed=1;callback_entered_=true;active_=true;
            try{result_.values[0]=call&&use&&call(*use,&result_.detail);}catch(...){result_.detail="original file access callback threw";}
            if(result_.detail.size()>1024)result_.detail.resize(1024);for(auto& c:result_.detail)if(!c)c='?';
            active_=false;callback_exited_=true;
        }else result_=native(intent_);
        if(result_.sequence!=sequence_||result_.api!=api||(api!=Api::OpenPrevious&&result_.handle!=h)||
            (api==Api::OpenPrevious&&result_.values[0]&&result_.handle==observer_.binding.borrow.handle)){
            fatal_=true;closed_=true;error_="original scope result changed its API/handle identity";return false;}
        apply(result_);std::vector<uint8_t> encoded;if(!encode_file_access_scope_result(result_,encoded,nullptr)){fatal_=true;closed_=true;error_="original scope result is not canonical";return false;}
        bool saved=false;try{saved=observer_.complete(result_);}catch(...){}
        if(!saved){closed_=true;error_="original scope return was not acknowledged";return false;}pending_=false;
        const bool success=api==Api::OpenPrevious?previous_known_:api==Api::PreviousStatistics?statistics_:api==Api::PreviousUser?user_:api==Api::PreviousSession?session_:
            api==Api::TargetStatistics?target_checked_:api==Api::SetTarget?started_:result_.values[0]!=0;
        if(!success){closed_=true;error_=result_.detail.empty()?"original scope operation failed":result_.detail;}else error_.clear();return success;
    }
    bool recover(){
        if(pending_&&authorized_&&!veto_){try{observer_.complete(result_);}catch(...){}}
        if(restore_pending_&&restore_authorized_&&restore_result_.sequence){try{observer_.complete_restore(restore_result_);}catch(...){}}
        bool saved=false;try{saved=observer_.recover_cleanup();}catch(...){}if(!saved)return false;
        pending_=restore_pending_=false;error_.clear();return !fatal_;}
public:
    FileAccessScope(std::shared_ptr<IOriginalFileAccessBorrow> b,FileAccessScopeObserver o,FileAccessScopeApiProvider api):borrow_(std::move(b)),observer_(std::move(o)),api_(std::move(api)){}
    ~FileAccessScope(){if(previous_)CloseHandle(handle(previous_));if(verification_)CloseHandle(handle(verification_));}
    void initialize(std::string* error){std::lock_guard lock(mutex_);ControlCleanupContext context;FILETIME created{},exited{},kernel{},user{};
        if(!capture_control_cleanup_process(context,&error_)||!GetThreadTimes(GetCurrentThread(),&created,&exited,&kernel,&user)){closed_=true;if(error)*error=error_;return;}
        preparation_={observer_.binding,{{context.process_id,context.os_session_id,context.process_created,context.store.owner_sid},GetCurrentThreadId(),(static_cast<uint64_t>(created.dwHighDateTime)<<32)|created.dwLowDateTime}};
        try{prepared_=observer_.prepare_owner(preparation_);}catch(...){}
        if(!prepared_){closed_=true;error_="original scope preparation was not acknowledged";if(error)*error=error_;return;}
        initialized_=true;if(error)*error=error_;
    }
    bool ready()const override{std::unique_lock lock(mutex_,std::try_to_lock);return lock.owns_lock()&&initialized_&&!closed_&&!pending_&&!fatal_&&!run_attempted_&&borrow_->ready();}
    bool run(const std::function<bool(const FileAccessScopeUse&,std::string*)>& callback,std::string* error)override{
        if(error)error->clear();std::unique_lock lock(mutex_,std::try_to_lock);
        if(!lock.owns_lock()){if(error)*error="original file access scope is already executing";return false;}
        if(!initialized_||closed_||pending_||fatal_||run_attempted_||!borrow_->ready()||!current_thread(preparation_.thread)||!callback){if(error)*error="scope must execute once on its original thread and live borrow";return false;}
        run_attempted_=true;
        FileAccessScopeUse use;
        try{const auto self=weak_from_this();use=FileAccessScopeUse(preparation_,[self]{auto s=self.lock();return s&&s->active_&&!s->closed_&&current_thread(s->preparation_.thread)&&s->borrow_->ready();});}
        catch(...){closed_=true;thread_exited_=true;if(error)*error="cannot prepare the original file access call capability";return false;}
        // Creation and execution may be separated by other work on this same
        // thread. Capture its previous context at this actual call boundary,
        // rather than restoring an identity that was observed at creation.
        if(!perform(Api::OpenPrevious,false,0)||
            (previous_&&(!perform(Api::PreviousStatistics,false,previous_)||!perform(Api::PreviousUser,false,previous_)||!perform(Api::PreviousSession,false,previous_)))){
            thread_exited_=true;if(error)*error=error_;return false;
        }
        if(!previous_known_||(!no_token_&&!(statistics_&&user_&&session_&&valid_file_access_identity(previous_identity_)))||
            (observer_.binding.mode==FileAccessScopeMode::Impersonation?observer_.binding.borrow.identity.type!=TokenImpersonation:!no_token_||observer_.binding.borrow.identity.type!=TokenPrimary)){
            closed_=true;thread_exited_=true;error_="scope cannot adopt an unmodeled previous or target thread identity";if(error)*error=error_;return false;
        }
        if(!perform(Api::TargetStatistics,false,observer_.binding.borrow.handle)){thread_exited_=true;if(error)*error=error_;return false;}
        restore_preparation_={preparation_,previous_,no_token_,previous_identity_};restore_intent_={observer_.binding.restore_object,1,previous_,Api::Restore,false,preparation_.thread};
        restore_attempted_=restore_pending_=true;try{restore_authorized_=observer_.prepare_restore(restore_preparation_,restore_intent_);}catch(...){}
        if(!restore_authorized_){closed_=true;thread_exited_=true;error_="original restoration intent was not acknowledged; no target identity was installed";if(error)*error=error_;return false;}
        bool body=false;try{if(perform(Api::SetTarget,false,observer_.binding.borrow.handle)&&!closed_&&borrow_->ready())body=perform(Api::Call,false,observer_.binding.borrow.handle,callback,&use);}catch(...){closed_=true;error_="original scope execution failed; restore its preauthorized thread identity";}
        // There is deliberately no new disk intent between a lost SetTarget /
        // Call acknowledgement and restoration on this same original thread.
        bool saved=false;
        try{restore_result_=native(restore_intent_);std::vector<uint8_t> bytes;
            if(restore_result_.api!=Api::Restore||restore_result_.sequence!=1||restore_result_.handle!=previous_||
                (restore_result_.values[1]&&(restore_result_.verification==previous_||restore_result_.verification==observer_.binding.borrow.handle)))std::terminate();
            apply(restore_result_);if(!encode_file_access_scope_result(restore_result_,bytes,nullptr))std::terminate();saved=observer_.complete_restore(restore_result_);
        }catch(...){if(!restored_)std::terminate();}
        active_=false;thread_exited_=true;
        // Continuing a worker under an unknown identity is not a recoverable
        // ordinary return. This matches the existing ScopedFileAccess contract.
        if(!restored_)std::terminate();
        restore_pending_=!saved;const bool verified=restore_verified(restore_result_);const bool success=body&&saved&&verified&&!pending_&&!fatal_&&!closed_&&borrow_->ready();
        run_succeeded_=success;closed_=true;if(!success&&error_.empty())error_=!saved?"original restoration result was not acknowledged":!verified?"restored original token identity could not be reverified":"original scope did not complete its callback";
        if(error)*error=success?std::string{}:error_;return success;
    }
    void close_admission()override{closed_=true;}
    FileAccessScopeStatus status()const override{std::unique_lock lock(mutex_,std::try_to_lock);if(lock.owns_lock())return status_locked();FileAccessScopeStatus s;s.object=observer_.binding.object;s.observed=true;s.ordinary_closed=closed_;s.calling=true;return s;}
    FileAccessScopeStatus cleanup()override{close_admission();std::unique_lock lock(mutex_,std::try_to_lock);if(!lock.owns_lock())return status();
        if(!recover()||(started_&&(!restored_||!thread_exited_)))return status_locked();
        if(verification_&&(!perform(Api::CloseVerification,true,verification_)||verification_))return status_locked();
        if(previous_&&(!perform(Api::ClosePrevious,true,previous_)||previous_))return status_locked();error_.clear();return status_locked();}
};
}
std::shared_ptr<IObservedFileAccessScope> create_observed_file_access_scope(std::shared_ptr<IOriginalFileAccessBorrow> borrow,FileAccessScopeObserver observer,std::string* error,FileAccessScopeApiProvider api){
    if(error)error->clear();if(!borrow||!borrow->ready()||borrow->binding()!=observer.binding.borrow||!observer.retain_original||!observer.prepare_owner||!observer.prepare||!observer.not_submitted||!observer.complete||!observer.prepare_restore||!observer.complete_restore||!observer.recover_cleanup){if(error)*error="scope lacks its original token borrow and durable callbacks";return {};}
    auto scope=std::make_shared<detail::FileAccessScope>(std::move(borrow),observer,std::move(api));bool retained=false;try{retained=observer.retain_original(scope);}catch(...){}
    if(!retained){if(error)*error="original scope retention was not acknowledged";return {};}
    try{scope->initialize(error);}catch(...){scope->close_admission();if(error)*error="original scope initialization failed; retain its actual token handles";}return scope;
}
} // namespace chast
