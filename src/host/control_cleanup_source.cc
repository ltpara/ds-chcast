#include "chast/control_cleanup_source.h"
#include "chast/control_cleanup_file_access_scope.h"
#include "chast/control_cleanup_barrier.h"
#include "chast/file_owner.h"
#include <openssl/sha.h>
#include <algorithm>
#include <atomic>
#include <mutex>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
using Api = FileSourceApi;
constexpr uint64_t kMaxSourceBytes = 16ull * 1024 * 1024 * 1024;
bool fail(std::string* e, const char* s) { if (e) *e = s; return false; }
void number(Bytes& b, uint64_t v, unsigned width = 8) { for (unsigned n = 0; n < width; ++n) b.push_back(static_cast<uint8_t>(v >> (8*n))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 2); b.insert(b.end(), s.begin(), s.end()); }
void hash(Bytes& b, const Bytes& v) { std::array<uint8_t,32> h{}; SHA256(v.data(), v.size(), h.data()); b.insert(b.end(), h.begin(), h.end()); }
bool nonce(const std::string& s) { return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9' || c >= 'a' && c <= 'f'; }); }
bool tagged(const Bytes& b, const char* s) { return b.size() >= 4 && std::equal(b.begin(), b.begin()+4, s); }
bool nonzero(const std::array<uint8_t,32>& b) { return std::any_of(b.begin(), b.end(), [](auto v) { return v; }); }
bool file_api(Api a) { return a == Api::Read || a == Api::HashChunk || a == Api::Seek; }
bool native_bytes(const FileSourceNativeEvidence& n, Bytes& out) {
    // A successfully queried file can exceed the transfer limit. Preserve that
    // original observation so the logical Bind can refuse it and still retire.
    if (!n.sequence || !n.handle || n.handle == UINT64_MAX || n.length > INT64_MAX || n.position > kMaxSourceBytes ||
        n.api < 1 || n.api > 13 || n.requested > kFileObjectChunk || n.transferred > n.requested || !nonzero(n.preparation) ||
        !tagged(n.intent, "CFI1") || n.intent.size() > 4096 || n.result.size() > 4096 ||
        (n.observed != !n.result.empty()) || (n.observed && (!n.submitted || !tagged(n.result, "CFR1"))) ||
        (n.acknowledged && (!n.submitted || !n.observed)) || (n.succeeded && !n.observed)) return false;
    Bytes b; number(b,n.sequence); number(b,n.handle); number(b,n.api,1); number(b,n.offset); number(b,n.length); number(b,n.position);
    number(b,n.requested,4); number(b,n.transferred,4); number(b,n.submitted,1); number(b,n.observed,1); number(b,n.acknowledged,1); number(b,n.succeeded,1);
    number(b,n.identity.volume); b.insert(b.end(),n.identity.file_id.begin(),n.identity.file_id.end()); number(b,n.identity.created); number(b,n.identity.attributes,4); number(b,n.identity.links,4);
    b.insert(b.end(),n.preparation.begin(),n.preparation.end()); b.insert(b.end(),n.bytes.begin(),n.bytes.end()); hash(b,n.intent); hash(b,n.result); out.swap(b); return true;
}
}
bool encode_file_source_binding(const FileSourceBinding& p, Bytes& out, std::string* error) {
    out.clear(); if (error) error->clear(); Bytes access;
    const auto& a = p.access.binding;
    const std::array<uint64_t,5> ids{p.resource,p.file_resource,a.resource,a.restore_resource,p.barrier.resource};
    const std::array<std::string,7> objects{p.object,p.file_object,a.object,a.restore_object,p.barrier.object,a.borrow.object,a.borrow.owner};
    for (size_t n=0;n<ids.size();++n) if (ids[n]<64 || std::find(ids.begin(),ids.begin()+n,ids[n])!=ids.begin()+n) return fail(error,"source binding reuses an original resource ID");
    for (size_t n=0;n<objects.size();++n) if (!nonce(objects[n]) || std::find(objects.begin(),objects.begin()+n,objects[n])!=objects.begin()+n) return fail(error,"source binding reuses an original object nonce");
    if (!p.request.transfer_id || !nonce(p.request.generation) || !valid_file_object_leaf(p.request.final_leaf) ||
        !valid_cleanup_barrier_ref(p.barrier) || a.borrow.call != p.barrier || !encode_file_access_scope_preparation(p.access,access,error))
        return fail(error,"source binding lacks its original transfer/access/call");
    Bytes b{'C','S','B','1'}; number(b,p.resource); text(b,p.object); number(b,p.file_resource); text(b,p.file_object);
    number(b,p.request.transfer_id,4); text(b,p.request.generation); number(b,p.request.final_leaf.size(),2); for(auto c:p.request.final_leaf)number(b,static_cast<uint16_t>(c),2);
    number(b,access.size(),2); b.insert(b.end(),access.begin(),access.end()); number(b,p.barrier.resource); text(b,p.barrier.object); out.swap(b); return true;
}
bool encode_file_source_intent(const FileSourceIntent& i, Bytes& out, std::string* error) {
    out.clear(); if(error)error->clear();
    if (!nonce(i.object) || !i.sequence || i.api < Api::Bind || i.api > Api::Release || i.cleanup != (i.api == Api::Release) || i.offset > kMaxSourceBytes ||
        (file_api(i.api) ? !i.native_sequence || !i.handle || i.handle == UINT64_MAX : i.native_sequence || i.handle || i.offset || i.requested) ||
        (i.api == Api::Read || i.api == Api::HashChunk ? !i.requested || i.requested > kFileObjectChunk : i.requested != 0))
        return fail(error,"source intent lacks its exact original logical/native operation");
    Bytes b{'C','S','I','2'}; text(b,i.object); number(b,i.sequence); number(b,static_cast<uint8_t>(i.api),1); number(b,i.cleanup,1);
    number(b,i.native_sequence); number(b,i.handle); number(b,i.offset); number(b,i.requested,4); out.swap(b); return true;
}
bool encode_file_source_result(const FileSourceResult& r, Bytes& out, std::string* error) {
    out.clear(); if(error)error->clear(); Bytes native;
    if (!r.sequence || r.api < Api::Bind || r.api > Api::Release || r.count > kFileObjectChunk || r.hashed > kMaxSourceBytes || r.position > kMaxSourceBytes ||
        r.error.size() > 1024 || r.error.find('\0') != std::string::npos ||
        (r.native.sequence && !native_bytes(r.native,native)) || ((file_api(r.api) || r.api == Api::Bind) && r.success && native.empty()))
        return fail(error,"source result lacks its bounded original outcome/native evidence");
    Bytes b{'C','S','R','2'}; number(b,r.sequence); number(b,static_cast<uint8_t>(r.api),1); number(b,r.success,1); number(b,r.eof,1);
    number(b,r.count); number(b,r.hashed); number(b,r.position); b.insert(b.end(),r.digest.begin(),r.digest.end()); number(b,native.size(),2); b.insert(b.end(),native.begin(),native.end()); text(b,r.error); out.swap(b); return true;
}
struct ControlCleanupSourceJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    FileSourceBinding binding;
    FileSourceCallObservation original;
    std::atomic<std::shared_ptr<FileSourceCallObservation>> gate;
    Bytes preparation,intent,result,terminal,bind_proof,hash_proof;
    FileSourceIntent last;
    FileSourceResult outcome;
    uint64_t sequence=0,length=0,position=0,hashed=0,reads=0,native_sequence=0;
    FileSourceNativeEvidence native_origin;
    std::array<uint8_t,32> digest{};
    bool attempted=false,prepared=false,retained=false,retiring=false,pending=false,authorized=false,veto=false,fatal=false;
    std::atomic<bool> done{false};
    bool bound=false,hash_started=false,hash_finished=false,eof=false,released=false;
    mutable std::mutex mutex;
    bool snapshot(ControlCleanupResource& out,bool& exists,std::string* error) {
        exists=false;if(journal->requires_reopen()&&!journal->reconcile(error))return false;
        const auto sessions=journal->sessions();const auto s=std::find_if(sessions.begin(),sessions.end(),[&](const auto& s){return s.context==context;});
        if(s==sessions.end())return fail(error,"original source session disappeared");
        const auto r=std::find_if(s->resources.begin(),s->resources.end(),[&](const auto& r){return r.id==binding.resource;});if(r==s->resources.end())return true;
        if(r->kind!=ControlCleanupResourceKind::FileSource||r->prepared!=preparation||r->disposition==ControlCleanupDisposition::Abandoned)return fail(error,"original source preparation was replaced or abandoned");
        out=*r;exists=true;return true;
    }
    bool retire(std::string* error) { retiring=true;ControlCleanupResource r;bool exists;
        if(!snapshot(r,exists,error))return false;if(!exists)return !prepared&&!sequence;
        return r.disposition!=ControlCleanupDisposition::Open||journal->retire(context.session_id,binding.resource,error);
    }
    bool settle(std::string* error) {
        if(!pending)return true;ControlCleanupResource r;bool exists;if(!snapshot(r,exists,error)||!exists)return false;
        if(veto){if(r.effect_sequence==sequence&&!r.effect_pending){if(!r.effect_not_submitted||r.effect_intent!=intent)return false;}
            else if(!journal->effect_not_submitted(context.session_id,binding.resource,sequence,intent,error))return false;}
        else{if(!authorized||result.empty()||r.effect_sequence!=sequence||r.effect_intent!=intent||r.effect_not_submitted)return false;
            if(r.effect_pending){if(!journal->effect_result(context.session_id,binding.resource,sequence,result,error))return false;}
            else if(r.effect_result!=result)return false;}
        pending=false;return true;
    }
    bool permitted(const FileSourceIntent& i) const {
        if(i.cleanup!=retiring)return false;
        if(file_api(i.api)&&(i.handle!=native_origin.handle||i.native_sequence!=native_sequence+1))return false;
        switch(i.api){
        case Api::Bind:return !sequence&&!bound;
        case Api::HashStart:return bound&&!hash_started&&position==0;
        case Api::HashChunk:return bound&&hash_started&&!hash_finished&&!eof&&i.offset==position&&position==hashed;
        case Api::HashFinish:return bound&&hash_started&&!hash_finished&&eof&&hashed==length;
        case Api::Read:return bound&&hash_finished&&i.offset==position;
        case Api::Seek:return bound&&(!hash_started||hash_finished)&&i.offset<=length;
        case Api::Release:return true;
        }return false;
    }
    bool valid_result(const FileSourceResult& r) const {
        if(r.sequence!=sequence||r.api!=last.api)return false;
        if(file_api(r.api)){
            const auto& n=r.native;const auto native_api=static_cast<uint8_t>(r.api==Api::Seek?FileObjectApi::Seek:FileObjectApi::Read);
            if(n.sequence&&(n.sequence!=last.native_sequence||n.handle!=last.handle||n.api!=native_api||n.offset!=last.offset||n.requested!=last.requested||r.position!=n.position))return false;
            if(n.sequence&&(n.preparation!=native_origin.preparation||!n.identity.same_object(native_origin.identity)||n.length!=length))return false;
            if(!n.sequence&&(r.success||r.position!=position||r.count))return false;
            if(r.success&&(!n.acknowledged||!n.succeeded||r.count!=(r.api==Api::Seek?0:n.transferred)))return false;
        }
        if(r.api==Api::Bind&&r.success){const auto& n=r.native;
            if(!n.acknowledged||!n.succeeded||n.length>kMaxSourceBytes||n.sequence!=2||n.api!=static_cast<uint8_t>(FileObjectApi::QueryIdentity)||!n.identity.created||n.identity.attributes&(0x10|0x400)||
                std::none_of(n.identity.file_id.begin(),n.identity.file_id.end(),[](auto v){return v;})||n.position!=0||r.position!=0)return false;
        }
        if(r.api==Api::HashChunk&&r.success&&(r.hashed!=hashed+r.count||r.hashed>length||r.eof!=(r.count==0)||!nonzero(r.digest)))return false;
        if(r.api==Api::HashFinish&&r.success&&(r.hashed!=length||!nonzero(r.digest)||r.digest!=digest))return false;
        if(r.api!=Api::HashStart&&r.api!=Api::HashChunk&&r.api!=Api::HashFinish&&(r.hashed!=hashed||r.digest!=digest))return false;
        return true;
    }
    void observe(const FileSourceResult& r) {
        if(r.native.sequence){position=r.native.position;native_sequence=r.native.sequence;}
        if(r.api==Api::Bind&&r.success){bound=true;length=r.native.length;native_origin=r.native;bind_proof=result;}
        if(r.api==Api::HashStart&&r.success){hash_started=true;hashed=0;digest=r.digest;}
        if(r.api==Api::HashChunk&&r.success){hashed=r.hashed;digest=r.digest;eof=r.eof;}
        if(r.api==Api::HashFinish&&r.success){hash_finished=true;hash_proof=result;}
        if(r.api==Api::Read&&r.success)++reads;
        if(r.api==Api::Release&&r.success)released=true;
    }
};
ControlCleanupSourceJournal::ControlCleanupSourceJournal(std::unique_ptr<Impl> p):impl_(std::move(p)){}
ControlCleanupSourceJournal::~ControlCleanupSourceJournal()=default;
std::shared_ptr<ControlCleanupSourceJournal> ControlCleanupSourceJournal::allocate(std::shared_ptr<ControlCleanupJournal> j,const ControlCleanupContext& c,FileSourceBinding b,std::string* error){
    if(error)error->clear();b.object=generate_control_cleanup_id();Bytes encoded;
    if(!j||b.access.thread.process!=DirectoryProcess{c.process_id,c.os_session_id,c.process_created,c.store.owner_sid}||!encode_file_source_binding(b,encoded,error))return {};
    const auto sessions=j->sessions();const auto s=std::find_if(sessions.begin(),sessions.end(),[&](const auto& s){return s.context==c&&!s.ended;});
    if(s==sessions.end()||std::any_of(s->resources.begin(),s->resources.end(),[&](const auto& r){return r.id==b.resource;}))return {};
    auto p=std::make_unique<Impl>();p->journal=std::move(j);p->context=c;p->binding=std::move(b);p->preparation={'C','S','P','2'};hash(p->preparation,encoded);
    p->preparation.insert(p->preparation.end(),encoded.begin(),encoded.end());return std::shared_ptr<ControlCleanupSourceJournal>(new ControlCleanupSourceJournal(std::move(p)));
}
bool ControlCleanupSourceJournal::prepare_binding(std::string* error){std::lock_guard lock(impl_->mutex);if(impl_->attempted||impl_->retiring)return false;impl_->attempted=true;
    impl_->prepared=impl_->journal->prepare_with_cleanup(impl_->context.session_id,impl_->binding.resource,ControlCleanupResourceKind::FileSource,impl_->preparation,16,error);return impl_->prepared;
}
FileSourceObserver ControlCleanupSourceJournal::observer(){const auto self=shared_from_this();FileSourceObserver o;o.binding=impl_->binding;
    o.retain_original=[self](auto original){return self->retain_original(std::move(original));};o.prepare=[self](const auto& i){return self->prepare(i);};o.not_submitted=[self](const auto& i){return self->not_submitted(i);};
    o.complete=[self](const auto& r){return self->complete(r);};o.recover_cleanup=[self]{return self->recover_cleanup();};return o;
}
bool ControlCleanupSourceJournal::retain_original(FileSourceCallObservation original){std::lock_guard lock(impl_->mutex);
    if(!impl_->prepared||impl_->retained||impl_->retiring||!original.read||!original.close_admission||!original.retry)return false;
    impl_->original=std::move(original);impl_->gate=std::make_shared<FileSourceCallObservation>(impl_->original);impl_->retained=true;return true;
}
bool ControlCleanupSourceJournal::prepare(const FileSourceIntent& i){std::lock_guard lock(impl_->mutex);Bytes encoded;std::string error;
    if(!impl_->retained||!impl_->prepared||impl_->pending||impl_->fatal||impl_->done||impl_->released||i.object!=impl_->binding.object||
        impl_->sequence==UINT64_MAX||i.sequence!=impl_->sequence+1||!encode_file_source_intent(i,encoded,&error))return false;
    const bool permitted=impl_->permitted(i);
    // Keep the exact original attempt before a domain veto. Its NotSubmitted
    // observation must settle this sequence before the reader can release its
    // original reference; it never grants permission to execute a native API.
    impl_->last=i;impl_->sequence=i.sequence;impl_->intent=std::move(encoded);impl_->result.clear();impl_->pending=true;impl_->authorized=impl_->veto=false;
    if(!permitted)return false;
    impl_->authorized=i.cleanup?impl_->journal->cleanup_intent(impl_->context.session_id,impl_->binding.resource,i.sequence,impl_->intent,&error):impl_->journal->effect_intent(impl_->context.session_id,impl_->binding.resource,i.sequence,impl_->intent,&error);return impl_->authorized;
}
bool ControlCleanupSourceJournal::not_submitted(const FileSourceIntent& i){std::lock_guard lock(impl_->mutex);if(!impl_->pending||impl_->last!=i||!impl_->result.empty())return false;impl_->authorized=false;impl_->veto=true;return true;}
bool ControlCleanupSourceJournal::complete(const FileSourceResult& r){std::lock_guard lock(impl_->mutex);Bytes b;std::string error;
    if(impl_->fatal||!impl_->authorized||impl_->veto||r.sequence!=impl_->sequence||r.api!=impl_->last.api||!encode_file_source_result(r,b,&error))return false;
    if(!impl_->result.empty()){if(impl_->result!=b){impl_->fatal=true;return false;}}
    else{if(!impl_->valid_result(r))return false;impl_->result=std::move(b);impl_->outcome=r;impl_->observe(r);}return impl_->settle(&error);
}
bool ControlCleanupSourceJournal::recover_cleanup(){std::lock_guard lock(impl_->mutex);std::string error;return !impl_->fatal&&impl_->retire(&error)&&impl_->settle(&error);}
void ControlCleanupSourceJournal::close_admission(){const auto original=impl_->gate.load();if(original&&original->close_admission)original->close_admission();}
bool ControlCleanupSourceJournal::begin_retirement(std::string* error){close_admission();std::lock_guard lock(impl_->mutex);return impl_->retire(error);}
bool ControlCleanupSourceJournal::retry(std::string* error){FileSourceCallObservation original;
    {std::lock_guard lock(impl_->mutex);if(impl_->done)return true;original=impl_->original;}
    if(original.retry)original.retry();const auto s=original.status();std::lock_guard lock(impl_->mutex);
    if(!impl_->retiring||impl_->fatal||impl_->pending)return false;
    if(impl_->retained&&(!s.complete()||s.binding!=impl_->binding||s.sequence!=impl_->sequence||s.bound!=impl_->bound||s.hash_started!=impl_->hash_started||s.hash_finished!=impl_->hash_finished||
        s.hashed!=impl_->hashed||s.position!=impl_->position||s.digest!=impl_->digest||s.returned_reads>impl_->reads||(s.hash_returned&&!impl_->hash_finished)||!impl_->released))return fail(error,"source lacks exact original call/hash/reference retirement");
    ControlCleanupResource r;bool exists;if(!impl_->snapshot(r,exists,error))return false;
    Bytes proof{'C','S','E','1'};hash(proof,impl_->preparation);number(proof,impl_->retained,1);number(proof,impl_->sequence);number(proof,impl_->bound,1);number(proof,impl_->hash_started,1);number(proof,impl_->hash_finished,1);
    number(proof,impl_->hashed);number(proof,impl_->position);number(proof,s.hash_returned,1);number(proof,s.returned_reads);proof.insert(proof.end(),impl_->digest.begin(),impl_->digest.end());
    hash(proof,impl_->bind_proof);hash(proof,impl_->hash_proof);hash(proof,impl_->intent);hash(proof,impl_->result);
    if(exists){if(r.disposition==ControlCleanupDisposition::Verified){if(r.retirement_evidence!=proof)return false;}else if(!impl_->journal->verify(impl_->context.session_id,impl_->binding.resource,proof,error))return false;}
    else if(impl_->prepared||impl_->sequence)return false;
    impl_->terminal=std::move(proof);impl_->gate={};impl_->original={};impl_->done=true;return true;
}
bool ControlCleanupSourceJournal::verified()const{return impl_->done.load();}
bool ControlCleanupSourceJournal::creation_authorized()const{std::lock_guard lock(impl_->mutex);return impl_->prepared&&!impl_->retiring&&!impl_->fatal&&!impl_->done&&!impl_->bound;}
bool ControlCleanupSourceJournal::native_authorized(uint64_t sequence,uint64_t handle,uint8_t api,uint64_t offset,uint32_t requested)const{std::lock_guard lock(impl_->mutex);const auto& i=impl_->last;
    return !impl_->retiring&&!impl_->fatal&&impl_->pending&&impl_->authorized&&!impl_->veto&&file_api(i.api)&&i.native_sequence==sequence&&i.handle==handle&&i.offset==offset&&i.requested==requested&&
        api==static_cast<uint8_t>(i.api==Api::Seek?FileObjectApi::Seek:FileObjectApi::Read);
}
bool ControlCleanupSourceJournal::belongs_to(const std::shared_ptr<ControlCleanupJournal>& j,const ControlCleanupContext& c,uint64_t file,const std::string& object)const{return impl_->journal==j&&impl_->context==c&&impl_->binding.file_resource==file&&impl_->binding.file_object==object;}
const FileSourceBinding& ControlCleanupSourceJournal::binding()const{return impl_->binding;}
std::vector<uint8_t> ControlCleanupSourceJournal::evidence()const{std::lock_guard lock(impl_->mutex);return impl_->done?impl_->terminal:Bytes{};}
} // namespace chast
