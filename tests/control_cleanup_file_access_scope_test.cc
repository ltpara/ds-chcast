#define NOMINMAX
#include <windows.h>
#include "chast/control_cleanup_admission.h"
#include "chast/machine_state_security.h"
#include "test_workdir.h"
#include "../src/win/file_access_query.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <exception>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

namespace {
using namespace chast;
using Api=FileAccessScopeApi;
int failures=0;
void check(bool v,const char* s){std::printf("%s %s\n",v?"PASS":"FAIL",s);if(!v)++failures;}
bool wait(const std::function<bool()>& read){const auto end=std::chrono::steady_clock::now()+std::chrono::seconds(5);while(!read()&&std::chrono::steady_clock::now()<end)std::this_thread::sleep_for(std::chrono::milliseconds(5));return read();}
bool tag(const std::vector<uint8_t>& b,const char* s){return b.size()>=4&&std::equal(b.begin(),b.begin()+4,s);}
struct Fixture{
    std::filesystem::path base;
    ControlCleanupContext context;
    std::shared_ptr<ControlCleanupJournal> journal;
    std::shared_ptr<ControlCleanupFileAccessJournal> access_record;
    std::shared_ptr<IObservedFileAccess> access;
    std::shared_ptr<ControlCleanupBarrierJournal> barrier;
    std::shared_ptr<IOriginalFileAccessBorrow> borrow;
    std::shared_ptr<ControlCleanupFileAccessScopeJournal> record;
    std::shared_ptr<IObservedFileAccessScope> scope;
    bool impersonation=false,previous=false,retain_verification=false;
    std::atomic<bool> caller_exited{false},exact{true};
    std::map<Api,unsigned> counts;
    std::mutex mutex;
    FileAccessIdentity previous_identity;
    Fixture(bool fake=false,bool prior=false,ControlCleanupJournalOptions options={},bool standalone=true,std::filesystem::path isolated={}):impersonation(fake),previous(prior){
        base=isolated.empty()?chast_test::scratch_directory("access-scope-"+generate_control_cleanup_id()):std::move(isolated);if(base.empty())return;
        context.store.host_id="access-scope-fixture";context.store.host_fingerprint=std::string(64,'a');context.runtime_id=std::string(32,'1');context.session_id=std::string(32,'2');
        context.connection_id=1;context.subject="alice";context.revision.fill(8);context.policy_serial=17;std::string error;
        if(!capture_control_cleanup_process(context,&error)||!harden_machine_state_directory((base/"journal").wstring(),&error))return;
        journal=ControlCleanupJournal::open((base/"journal").wstring(),context.store,&error,std::move(options));if(!journal)return;
        if(!standalone)return;
        const auto kind=ControlCleanupResourceKind::FileSource;const auto id=16+static_cast<uint8_t>(kind);
        if(!journal->begin(context,&error)||!journal->prepare(context.session_id,id,kind,{'C','S','P','1',static_cast<uint8_t>(kind)},&error)||!journal->effect_intent(context.session_id,id,1,{'C','S','I','1',static_cast<uint8_t>(kind)},&error))return;
        access_record=ControlCleanupFileAccessJournal::allocate(journal,context,64,&error);if(!access_record)return;auto o=access_record->observer();
        o.retain_original=[this](auto native){if(!access_record->bind_original())return false;access=native;return true;};
        std::shared_ptr<void> source;if(fake){HANDLE token=nullptr;if(!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token))return;source={token,[](void* h){CloseHandle(h);}};}
        access=create_observed_file_access(source,o,&error,[this](const FileAccessIntent& i)->std::optional<FileAccessResult>{
            if(!impersonation||(i.api!=FileAccessApi::Statistics&&i.api!=FileAccessApi::Revalidate))return {};
            auto r=detail::query_original_access(i);r.identity.type=TokenImpersonation;r.identity.impersonation=SecurityImpersonation;return r;});
        if(!access||!access->ready()){std::printf("     token: %s\n",error.c_str());return;}
        previous_identity=access->status().identity;previous_identity.type=TokenImpersonation;previous_identity.impersonation=SecurityImpersonation;previous_identity.token^=uint64_t{1}<<48;
        barrier=ControlCleanupBarrierJournal::allocate(journal,context,80,kind,1,[this]{return CleanupBarrierProof{true,caller_exited.load(),{1,44}};},&error);
        if(!barrier||!barrier->prepare(&error)||!barrier->register_original({64,access_record->object_id(),CleanupBarrierMemberKind::Access},&error)||!access_record->register_call(barrier,&error))return;
        FileAccessBorrowObserver bo;bo.call=barrier->reference();bo.exit_evidence=[this]{return barrier->evidence();};borrow=access->borrow_call(bo,&error);
        if(!borrow||!borrow->ready())return;
        FileAccessScopeBinding binding;binding.resource=100;binding.restore_resource=101;binding.borrow=borrow->binding();binding.mode=fake?FileAccessScopeMode::Impersonation:FileAccessScopeMode::Process;
        record=ControlCleanupFileAccessScopeJournal::allocate(journal,context,binding,&error);
        if(!record||!barrier->register_original({100,record->object_id(),CleanupBarrierMemberKind::AccessScope},&error)||!access_record->register_scope(record,&error)||!borrow->attach_scope(record))record.reset();
    }
    FileAccessScopeResult synthetic(const FileAccessScopeIntent& i){FileAccessScopeResult r;r.api=i.api;r.sequence=i.sequence;r.handle=i.handle;r.executed=1;return r;}
    HANDLE duplicate(){HANDLE h=nullptr;DuplicateHandle(GetCurrentProcess(),reinterpret_cast<HANDLE>(static_cast<uintptr_t>(borrow->binding().handle)),GetCurrentProcess(),&h,0,FALSE,DUPLICATE_SAME_ACCESS);return h;}
    FileAccessResult fake_query(const FileAccessScopeIntent& i,uint64_t h,bool prior){auto a=i.api==Api::PreviousUser?FileAccessApi::User:i.api==Api::PreviousSession?FileAccessApi::Session:FileAccessApi::Statistics;
        auto r=detail::query_original_access({record->object_id(),i.sequence,h,a,false});if(a==FileAccessApi::Statistics){r.identity=prior?previous_identity:borrow->binding().identity;}return r;}
    std::optional<FileAccessScopeResult> provider(const FileAccessScopeIntent& i){
        if(i.api==Api::OpenPrevious&&previous){auto r=synthetic(i);const auto h=duplicate();r.values[0]=h!=nullptr;r.handle=reinterpret_cast<uintptr_t>(h);return r;}
        if(i.api==Api::PreviousStatistics||(i.api==Api::TargetStatistics&&impersonation)){auto r=synthetic(i);r.executed=0;r.query=fake_query(i,i.handle,i.api==Api::PreviousStatistics);return r;}
        if(i.api==Api::SetTarget&&impersonation){auto r=synthetic(i);r.values[0]=1;return r;}
        if(i.api==Api::Restore){auto r=synthetic(i);r.values[0]=1;
            if(!previous){r.executed=3;r.errors[1]=ERROR_NO_TOKEN;return r;}
            auto verification=duplicate();r.executed=15;r.values[1]=verification!=nullptr;r.verification=reinterpret_cast<uintptr_t>(verification);r.query=fake_query(i,r.verification,true);
            r.values[2]=r.query.values[0];r.errors[2]=r.query.errors[0];
            if(retain_verification)r.errors[3]=ERROR_ACCESS_DENIED;
            else {r.values[3]=CloseHandle(verification);r.errors[3]=r.values[3]?0:GetLastError();}return r;
        }
        return {};
    }
    std::shared_ptr<IObservedFileAccessScope> create(const std::function<void(FileAccessScopeObserver&)>& adjust={},FileAccessScopeApiProvider extra={}){
        if(!record)return {};auto o=record->observer();o.retain_original=[this](auto native){if(!record->bind_original())return false;scope=native;return true;};if(adjust)adjust(o);std::string error;
        scope=create_observed_file_access_scope(borrow,o,&error,[this,extra](const auto& i)->std::optional<FileAccessScopeResult>{
            std::vector<uint8_t> encoded;bool found=false;encode_file_access_scope_intent(i,encoded,nullptr);
            for(const auto& s:journal->sessions())for(const auto& r:s.resources)if(r.id==(i.api==Api::Restore?record->binding().restore_resource:record->resource_id())&&r.effect_pending&&r.effect_sequence==i.sequence&&r.effect_intent==encoded)found=true;
            if(!found)exact=false;{std::lock_guard lock(mutex);++counts[i.api];}if(extra)if(auto r=extra(i))return r;return provider(i);
        });if(!scope||!scope->ready())std::printf("     scope: %s\n",error.c_str());return scope;
    }
    unsigned count(Api api){std::lock_guard lock(mutex);return counts[api];}
    bool finish(){if(!scope||!record)return false;caller_exited=true;barrier->seal();std::string error;
        return wait([&]{if(!barrier->poll(&error)||!record->begin_retirement(&error)||!record->complete_retirement(scope->cleanup(),&error))return false;
            access->close_admission();return access_record->begin_retirement(&error)&&access_record->complete_retirement(access->cleanup(),&error);});}
    ~Fixture(){if(scope)finish();scope.reset();record.reset();borrow.reset();if(access){access->close_admission();std::string error;access_record->begin_retirement(&error);access_record->complete_retirement(access->cleanup(),&error);}access.reset();barrier.reset();access_record.reset();journal.reset();if(!base.empty()){std::error_code ec;std::filesystem::remove_all(base,ec);}}
};
void basic(bool impersonation,bool previous){Fixture f(impersonation,previous);auto scope=f.create();if(!scope||!scope->ready()){check(false,"scope initializes");return;}
    FileAccessScopeUse late;std::string error;bool other=false;std::thread wrong([&]{other=scope->run([](const auto&,auto){return true;},&error);});wrong.join();
    check(!other&&f.count(Api::SetTarget)==0&&f.count(Api::Restore)==0,"a replacement thread cannot start or restore the original access scope");
    unsigned called=0;bool foreign=true;const bool result=scope->run([&](const auto& use,auto){++called;late=use;std::thread other([&]{foreign=use.ready();});other.join();
        std::string nested_error;const bool nested=scope->run([](const auto&,auto){return true;},&nested_error);
        return use.ready()&&use.preparation().binding==f.record->binding()&&!foreign&&!scope->ready()&&!nested&&!nested_error.empty();},&error);
    check(result&&called==1&&!foreign&&!late.ready()&&f.count(Api::Restore)==1&&f.exact,
        impersonation?"the synthetic impersonation path uses a fresh original token observation and a preauthorized restoration on the same original thread":
            "the original process path records no target-token mutation and its call capability expires after restoration");
    check(!scope->run([](const auto&,auto){return true;},&error)&&f.finish()&&scope->status().complete()&&f.borrow->released()&&f.count(Api::Restore)==1,
        "the consumed scope cannot execute again and original scope proof precedes borrow return and token closure");
    bool scope_proof=false,parent=false;const auto sessions=f.journal->sessions();for(const auto& r:sessions[0].resources){scope_proof|=r.id==100&&tag(r.retirement_evidence,"CXT1");parent|=r.id==64&&tag(r.retirement_evidence,"CAT3");}
    check(scope_proof&&parent,"CXT1/CAT3 link the exact original callback, restore intent/result and independent token-scope lifetime");
}
void callback_failure(){Fixture f(true,true);auto scope=f.create();if(!scope||!scope->ready()){check(false,"failed callback scope initializes");return;}std::string error;
    check(!scope->run([](const auto&,auto)->bool{throw 1;},&error)&&!error.empty()&&f.count(Api::Restore)==1&&f.finish(),"a throwing original callback still restores its original thread and finitely retires its token handles");}
void original_store_writer(){
    std::atomic<DWORD> writer{0};std::atomic<bool> exact{true};std::atomic<unsigned> writes{0};
    ControlCleanupJournalOptions options;options.store_observer=[&](auto point){
        const auto id=GetCurrentThreadId();const auto previous=writer.exchange(id);if(previous&&previous!=id)exact=false;
        HANDLE token=nullptr;const auto has_token=OpenThreadToken(GetCurrentThread(),TOKEN_QUERY,TRUE,&token);const auto error=GetLastError();
        if(token)CloseHandle(token);if(has_token||error!=ERROR_NO_TOKEN)exact=false;
        if(point==ControlCleanupStorePoint::Commit)++writes;
    };
    Fixture f(true,true,options);auto scope=f.create();if(!scope||!scope->ready()){check(false,"original writer synthetic scope initializes");return;}
    const auto before=writes.load();std::string error;bool same_scope=false;
    const bool ran=scope->run([&](const auto& use,auto* local){
        const auto caller=GetCurrentThreadId();same_scope=use.ready()&&caller==use.preparation().thread.id&&caller!=writer.load();
        return same_scope&&f.journal->prepare(f.context.session_id,200,ControlCleanupResourceKind::Media,{9,4},local)&&
            f.journal->reconcile(local)&&use.ready()&&GetCurrentThreadId()==caller;
    },&error);
    check(ran&&same_scope&&exact&&writes.load()>before&&f.count(Api::SetTarget)==1&&f.count(Api::Restore)==1&&f.finish(),
        "synthetic target access and original restoration stay on the file caller while protected journal I/O uses a distinct non-impersonating writer");
}
void held_call(){Fixture f(true,true);auto entered=std::make_shared<std::atomic<bool>>(false),release=std::make_shared<std::atomic<bool>>(false);std::shared_ptr<IObservedFileAccessScope> scope;
    bool ran=false;std::thread original([&]{scope=f.create();if(scope&&scope->ready()){std::string error;ran=scope->run([&](const auto& use,auto){entered->store(use.ready());while(!release->load())std::this_thread::sleep_for(std::chrono::milliseconds(1));return true;},&error);}});
    const bool started=wait([&]{return entered->load();});if(!started){release->store(true);original.join();check(false,"original scoped callback enters");return;}
    f.caller_exited=true;f.barrier->seal();std::string error;f.barrier->poll(&error);f.access->close_admission();f.access_record->begin_retirement(&error);
    const auto start=std::chrono::steady_clock::now();const auto s=scope->cleanup();f.access->cleanup();
    const auto replacement=scope->run([](const auto&,auto){return true;},&error);
    check(s.calling&&!scope->ready()&&!replacement&&std::chrono::steady_clock::now()-start<std::chrono::milliseconds(250)&&!f.borrow->released()&&!f.access->status().token_closed&&f.count(Api::Restore)==0,
        "a premature outer barrier cannot replace a held original callback; cleanup stays nonblocking and performs no restoration from another thread");
    release->store(true);original.join();check(!ran&&f.count(Api::Restore)==1&&f.finish(),"late original callback return restores on that original thread before the retained scopes and token retire");
}
void changed_target(unsigned change){
    Fixture f(true,true);auto scope=f.create({},[&](const auto& i)->std::optional<FileAccessScopeResult>{
        if(i.api!=Api::TargetStatistics)return {};auto r=f.provider(i).value();
        if(change==0)r.query.identity.token^=uint64_t{1}<<47;
        else if(change==1)r.query.identity.modified^=uint64_t{1}<<47;
        else{r.query.values[0]=0;r.query.errors[0]=ERROR_ACCESS_DENIED;r.query.returned=0;r.query.identity={};}return r;
    });
    if(!scope||!scope->ready()){check(false,"changed-target fixture initializes");return;}
    std::string error;unsigned callbacks=0;
    check(!scope->run([&](const auto&,auto){++callbacks;return true;},&error)&&!error.empty()&&callbacks==0&&f.count(Api::SetTarget)==0&&f.count(Api::Restore)==0&&f.finish(),
        "changed TokenId/ModifiedId or a failed fresh query refuses target installation and retires the unused original scope");
}
void process_refuses_previous(){
    Fixture f(false,true);auto scope=f.create();std::string error;
    check(scope&&scope->ready()&&!scope->run([](const auto&,auto){return true;},&error)&&f.count(Api::SetTarget)==0&&f.count(Api::Restore)==0&&f.finish(),
        "default process mode cannot adopt an existing unmodeled thread token and closes only its independently queried previous handle");
}
void previous_at_call_boundary(bool impersonation){
    Fixture f(impersonation,false);auto scope=f.create();
    if(!scope||!scope->ready()){check(false,"call-boundary previous-token fixture initializes");return;}
    check(f.count(Api::OpenPrevious)==0,"scope creation never snapshots a previous thread identity that can become stale before its original call");
    f.previous=true;std::string error;unsigned callbacks=0;
    const auto ran=scope->run([&](const auto&,auto){++callbacks;return true;},&error);
    const auto s=scope->status();
    check(ran==impersonation&&callbacks==static_cast<unsigned>(impersonation)&&s.previous_known&&!s.no_token&&s.previous_identity==f.previous_identity&&
        f.count(Api::Restore)==static_cast<unsigned>(impersonation)&&f.finish(),
        "the actual call observes a newly present previous token: impersonation restores that exact original context and default process mode refuses it");
}
class CopiedBorrow final:public IOriginalFileAccessBorrow{
    FileAccessBorrowBinding binding_;
public:
    explicit CopiedBorrow(FileAccessBorrowBinding b):binding_(std::move(b)){}
    const FileAccessBorrowBinding& binding()const override{return binding_;}
    bool ready()const override{return true;}
    bool released()const override{return false;}
    bool finish(std::string*)override{return true;}
};
void admission_scope(bool held){
    Fixture f(true,true,{},false);if(!f.journal){check(false,"scope admission journal opens");return;}
    ControlCleanupCoordinator coordinator(f.journal);
    auto admission=std::dynamic_pointer_cast<ControlCleanupAdmission>(coordinator.prepare(f.context,false).owner);
    auto other=f.context;other.session_id=generate_control_cleanup_id();other.connection_id=2;other.subject="bob";
    auto sibling=std::dynamic_pointer_cast<ControlCleanupAdmission>(coordinator.prepare(other,false).owner);
    if(!admission||!sibling||!admission->begin_application().ok()||!sibling->begin_application().ok()){check(false,"scope admissions begin");return;}
    for(const auto& owner:{admission,sibling})for(unsigned n=2;n<=13;++n){const auto kind=static_cast<ControlCleanupResourceKind>(n);if(kind==ControlCleanupResourceKind::Transport)continue;
        owner->attach_resource_proof(kind,[kind]{return ControlCleanupProof{true,true,{static_cast<uint8_t>(kind),19}};});}
    std::string error;FileAccessObserver access_observer;
    if(!admission->prepare_file_access(access_observer,f.access_record,&error)){check(false,"admission token prepares");return;}
    HANDLE raw=nullptr;if(!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&raw)){check(false,"admission query token opens");return;}
    std::shared_ptr<void> source(raw,[](void* h){CloseHandle(h);});
    f.access=create_observed_file_access(source,access_observer,&error,[](const auto& i)->std::optional<FileAccessResult>{
        if(i.api!=FileAccessApi::Statistics&&i.api!=FileAccessApi::Revalidate)return {};auto r=detail::query_original_access(i);
        r.identity.type=TokenImpersonation;r.identity.impersonation=SecurityImpersonation;return r;});
    if(!f.access||!f.access->ready()||!admission->accept_file_access(f.access_record,f.access,&error)||
        !admission->prepare_cleanup_barrier(ControlCleanupResourceKind::FileSource,1,[&]{return CleanupBarrierProof{true,f.caller_exited.load(),{1,44}};},f.barrier,&error)){
        check(false,"admission owns its actual token and call barrier");return;}
    f.borrow=admission->borrow_file_access(f.access_record,f.access,f.barrier,&error);
    if(!f.borrow||!f.borrow->ready()){check(false,"admission original borrow enters");return;}
    f.previous_identity=f.borrow->binding().identity;f.previous_identity.token^=uint64_t{1}<<48;
    FileAccessScopeObserver observer;std::shared_ptr<ControlCleanupFileAccessScopeJournal> rejected;
    check(!admission->prepare_file_access_scope(std::make_shared<CopiedBorrow>(f.borrow->binding()),observer,rejected,&error)&&!rejected,
        "copied public token/barrier fields cannot replace the admission's actual native borrow");
    if(!admission->prepare_file_access_scope(f.borrow,observer,f.record,&error)){check(false,"admission scope allocates");return;}
    auto entered=std::make_shared<std::atomic<bool>>(false),release=std::make_shared<std::atomic<bool>>(!held);bool ran=false;
    const auto execute=[&]{auto scope=f.create([observer](auto& o){o=observer;});std::string failure;
        if(scope&&scope->ready()&&admission->accept_file_access_scope(f.record,scope,&failure))
            ran=scope->run([&](const auto& use,auto){entered->store(use.ready());while(!release->load())std::this_thread::sleep_for(std::chrono::milliseconds(1));return true;},&failure);};
    std::thread original;
    if(held)original=std::thread(execute);else execute();
    const bool started=wait([&]{return entered->load();});
    if(!started){release->store(true);if(original.joinable())original.join();check(false,"admission callback starts on the original thread");return;}
    f.caller_exited=true;f.barrier->seal();
    InputCleanupStatus input;input.thread_joined=true;QuicTransportCleanupStatus transport;
    transport.started=transport.permissions_closed=transport.connection_closed=transport.callbacks_drained=transport.streams_closed=true;
    admission->observe_cleanup(input,transport);sibling->observe_cleanup(input,transport);
    if(held){
        check(wait([&]{coordinator.retry();return sibling->verified();})&&!admission->verified()&&!f.record->verified()&&!f.borrow->released()&&!f.access->status().token_closed&&f.count(Api::Restore)==0,
            "coordinator retirement and even a premature outer exit cannot retire a held original scope; an unrelated subject still completes");
        release->store(true);original.join();
    }
    check(ran!=held&&wait([&]{coordinator.retry();return coordinator.retained()==0;})&&f.record->verified()&&f.access_record->verified()&&f.borrow->released()&&f.count(Api::Restore)==1&&f.exact,
        "coordinator retires only the exact original callback/restore and token borrow; parent-only revocation cannot report a successful scoped call");
    bool exact_aggregate=false;const auto sessions=f.journal->sessions();
    for(const auto& session:sessions)if(session.context==f.context)for(const auto& r:session.resources)if(r.id==16+static_cast<uint8_t>(ControlCleanupResourceKind::FileSource)){
        const auto& bytes=r.retirement_evidence;const auto& b=f.record->binding();std::vector<uint8_t> link;
        const auto append=[&](uint64_t v){for(unsigned n=0;n<8;++n)link.push_back(static_cast<uint8_t>(v>>(8*n)));};
        append(b.resource);link.insert(link.end(),b.object.begin(),b.object.end());append(b.restore_resource);link.insert(link.end(),b.restore_object.begin(),b.restore_object.end());
        exact_aggregate=tag(bytes,"CST2")&&std::search(bytes.begin(),bytes.end(),link.begin(),link.end())!=bytes.end();
    }
    check(exact_aggregate,"CST2 terminal source evidence binds both exact original scope and restoration resource IDs/nonces");
}
void reused_scope_handle(bool verification,ControlCleanupWritePoint point){
    auto enabled=std::make_shared<std::atomic<bool>>(false),reached=std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options;options.write_checkpoint=[enabled,reached,point](auto at){if(enabled->load()&&at==point)reached->store(true);return !reached->load();};
    Fixture f(true,true,options);f.retain_verification=verification;std::vector<HANDLE> events;uint64_t reused=0;const auto close=verification?Api::CloseVerification:Api::ClosePrevious;
    auto scope=f.create({},[&](const auto& i)->std::optional<FileAccessScopeResult>{
        if(i.api!=close)return {};auto r=f.synthetic(i);r.values[0]=CloseHandle(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(i.handle)));r.errors[0]=r.values[0]?0:GetLastError();
        if(r.values[0])for(unsigned n=0;n<64;++n){const auto h=CreateEventW(nullptr,TRUE,FALSE,nullptr);if(!h)break;events.push_back(h);if(reinterpret_cast<uintptr_t>(h)==i.handle){reused=i.handle;break;}}
        enabled->store(true);return r;
    });
    if(!scope||!scope->ready()){check(false,"scope handle reuse fixture initializes");for(auto h:events)CloseHandle(h);return;}
    std::string error;scope->run([](const auto&,auto){return true;},&error);f.record->begin_retirement(&error);scope->cleanup();
    check(reached->load()&&reused&&!f.record->verified()&&f.count(close)==1,
        "an independently owned previous/verification handle is reused after successful Close while its original result remains unacknowledged");
    enabled->store(false);reached->store(false);const auto finished=f.finish();bool alive=reused!=0;for(auto h:events)alive&=SetEvent(h)!=FALSE;
    check(finished&&alive&&f.count(close)==1,"scope recovery reconciles cached Close success without closing an unrelated newly reused event handle");
    for(auto h:events)CloseHandle(h);
}
int unsafe_restore_child(const std::filesystem::path& isolated){
    std::set_terminate([]{ExitProcess(86);});Fixture f(true,true,{},true,isolated);
    auto scope=f.create({},[&](const auto& i)->std::optional<FileAccessScopeResult>{
        if(i.api!=Api::Restore)return {};auto r=f.provider(i).value();r.values[0]=0;r.errors[0]=ERROR_ACCESS_DENIED;
        r.query.identity.token^=uint64_t{1}<<46;return r;
    });
    if(!scope||!scope->ready())return 88;std::string error;
    scope->run([](const auto&,auto){return true;},&error);return 87;
}
void unsafe_restore_isolated(){
    const auto isolated=chast_test::scratch_directory("access-scope-terminate-"+generate_control_cleanup_id());
    std::vector<wchar_t> executable(32768);const auto length=GetModuleFileNameW(nullptr,executable.data(),static_cast<DWORD>(executable.size()));
    if(isolated.empty()||!length||length>=executable.size()){check(false,"isolated restore-failure child prepares");return;}
    std::wstring command=L"\""+std::wstring(executable.data(),length)+L"\" --synthetic-restore-failure \""+isolated.wstring()+L"\"";
    STARTUPINFOW startup{};startup.cb=sizeof(startup);PROCESS_INFORMATION process{};
    const bool started=CreateProcessW(executable.data(),command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,isolated.c_str(),&startup,&process)!=FALSE;
    bool terminated=false;
    if(started){const auto waited=WaitForSingleObject(process.hProcess,15000);DWORD exit=0;
        terminated=waited==WAIT_OBJECT_0&&GetExitCodeProcess(process.hProcess,&exit)&&exit==86;
        if(waited!=WAIT_OBJECT_0){TerminateProcess(process.hProcess,89);WaitForSingleObject(process.hProcess,5000);}
        CloseHandle(process.hThread);CloseHandle(process.hProcess);}
    check(started&&terminated,"an isolated synthetic restoration failure terminates its original worker before any ordinary continuation under an unproven identity");
    std::error_code ec;std::filesystem::remove_all(isolated,ec);
}
enum class Fault{Preparation,OpenIntent,OpenResult,StatsIntent,StatsResult,UserIntent,UserResult,SessionIntent,SessionResult,TargetIntent,TargetResult,RestorePreparation,RestoreIntent,SetIntent,SetResult,CallIntent,CallResult,RestoreResult,CloseIntent,CloseResult,VerifyIntent,VerifyResult};
void fault(ControlCleanupWritePoint point,Fault fault){auto enabled=std::make_shared<std::atomic<bool>>(false),reached=std::make_shared<std::atomic<bool>>(false),armed=std::make_shared<std::atomic<bool>>(true);
    auto skip=std::make_shared<std::atomic<unsigned>>(0);ControlCleanupJournalOptions options;options.write_checkpoint=[enabled,reached,skip,point](auto at){if(enabled->load()&&at==point){if(skip->load())skip->fetch_sub(1);else reached->store(true);}return !reached->load();};
    Fixture f(true,true,options);f.retain_verification=fault==Fault::VerifyIntent||fault==Fault::VerifyResult;
    const auto api=fault==Fault::OpenIntent||fault==Fault::OpenResult?Api::OpenPrevious:fault==Fault::StatsIntent||fault==Fault::StatsResult?Api::PreviousStatistics:
        fault==Fault::UserIntent||fault==Fault::UserResult?Api::PreviousUser:fault==Fault::SessionIntent||fault==Fault::SessionResult?Api::PreviousSession:
        fault==Fault::TargetIntent||fault==Fault::TargetResult?Api::TargetStatistics:fault==Fault::SetIntent||fault==Fault::SetResult?Api::SetTarget:
        fault==Fault::CallIntent||fault==Fault::CallResult?Api::Call:fault==Fault::VerifyIntent||fault==Fault::VerifyResult?Api::CloseVerification:Api::ClosePrevious;
    const bool result=fault==Fault::OpenResult||fault==Fault::StatsResult||fault==Fault::UserResult||fault==Fault::SessionResult||fault==Fault::TargetResult||fault==Fault::SetResult||fault==Fault::CallResult||fault==Fault::CloseResult||fault==Fault::VerifyResult;
    auto scope=f.create([=](auto& o){const auto owner=o.prepare_owner;const auto prepare=o.prepare;const auto complete=o.complete;const auto restore=o.prepare_restore;const auto restore_result=o.complete_restore;
        o.prepare_owner=[=](const auto& p){if(fault==Fault::Preparation&&armed->exchange(false))enabled->store(true);return owner(p);};
        o.prepare=[=](const auto& i){if(!result&&i.api==api&&fault!=Fault::Preparation&&fault!=Fault::RestorePreparation&&fault!=Fault::RestoreIntent&&fault!=Fault::RestoreResult&&armed->exchange(false))enabled->store(true);return prepare(i);};
        o.complete=[=](const auto& r){if(result&&r.api==api&&armed->exchange(false))enabled->store(true);return complete(r);};
        o.prepare_restore=[=](const auto& p,const auto& i){if((fault==Fault::RestorePreparation||fault==Fault::RestoreIntent)&&armed->exchange(false)){skip->store(fault==Fault::RestoreIntent?1:0);enabled->store(true);}return restore(p,i);};
        o.complete_restore=[=](const auto& r){if(fault==Fault::RestoreResult&&armed->exchange(false))enabled->store(true);return restore_result(r);};
    });
    if(!scope){check(false,"scope acknowledgement fixture retains its original native owner");return;}
    unsigned callbacks=0;std::string error;if(scope->ready())scope->run([&](const auto&,auto){++callbacks;return true;},&error);
    if(fault==Fault::CloseIntent||fault==Fault::CloseResult||fault==Fault::VerifyIntent||fault==Fault::VerifyResult){f.record->begin_retirement(&error);scope->cleanup();}
    const auto restores=f.count(Api::Restore),sets=f.count(Api::SetTarget),opens=f.count(Api::OpenPrevious),queries=f.count(Api::TargetStatistics);
    std::printf("     scope fault %u at %u\n",static_cast<unsigned>(fault),static_cast<unsigned>(point));
    check(reached->load()&&!scope->ready()&&!f.record->verified(),"lost original scope preparation/intent/result confirmation keeps the scope closed and retained");
    check((fault!=Fault::SetResult&&fault!=Fault::CallIntent&&fault!=Fault::CallResult&&fault!=Fault::RestoreResult)||restores==1,
        "preauthorized original restoration runs even while SetTarget/callback/storage result acknowledgements are unavailable");
    enabled->store(false);reached->store(false);
    check(f.finish()&&f.count(Api::Restore)==restores&&f.count(Api::SetTarget)==sets&&f.count(Api::OpenPrevious)==opens&&f.count(Api::TargetStatistics)==queries&&callbacks<=1,
        "cleanup reconciles exact original observations without replaying token acquisition, identity change, callback or restoration");
}
}
int wmain(int argc,wchar_t** argv){if(argc==3&&std::wstring(argv[1])==L"--synthetic-restore-failure")return unsafe_restore_child(argv[2]);
    std::setvbuf(stdout,nullptr,_IONBF,0);check(!FileAccessScopeUse{}.ready(),"a public default capability cannot authorize a file access call");
    basic(false,false);basic(true,false);basic(true,true);callback_failure();original_store_writer();held_call();
    for(unsigned n=0;n<3;++n)changed_target(n);process_refuses_previous();admission_scope(false);admission_scope(true);
    previous_at_call_boundary(false);previous_at_call_boundary(true);
    for(const auto point:{ControlCleanupWritePoint::Written,ControlCleanupWritePoint::Published})for(const bool verification:{false,true})reused_scope_handle(verification,point);
    unsafe_restore_isolated();
    for(const auto point:{ControlCleanupWritePoint::Written,ControlCleanupWritePoint::Published})for(unsigned n=0;n<=static_cast<unsigned>(Fault::VerifyResult);++n)fault(point,static_cast<Fault>(n));return failures?1:0;}
