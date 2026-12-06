#define NOMINMAX
#include <windows.h>
#include "chast/file_access_owner.h"
#include "chast/control_cleanup_journal.h"
#include "chast/control_cleanup_file_access.h"
#include "chast/control_cleanup_file_access_scope.h"
#include "file_access_query.h"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <map>

namespace chast {
namespace {
uint64_t bits(HANDLE h) { return reinterpret_cast<uintptr_t>(h); }
HANDLE handle(uint64_t h) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h)); }
bool token_statistics(const FileAccessIdentity& id) { return id.token && (id.type == TokenPrimary || id.type == TokenImpersonation) &&
    (id.type == TokenPrimary ? id.impersonation == 0 : id.impersonation <= SecurityDelegation); }
bool sid_text(const std::string& s) {
    if (s.size() < 7 || s.size() > 512 || !s.starts_with("S-1-")) return false;
    bool digit = false; for (size_t n = 4; n < s.size(); ++n) {
        if (s[n] >= '0' && s[n] <= '9') digit = true;
        else if (s[n] == '-' && digit) digit = false; else return false;
    } return digit;
}
class FileAccessOwner final : public IObservedFileAccess, public std::enable_shared_from_this<FileAccessOwner> {
    FileAccessObserver observer_;
    FileAccessApiProvider api_;
    FileAccessPreparation preparation_;
    std::shared_ptr<void> source_;
    uint64_t owned_ = 0, sequence_ = 0;
    FileAccessIdentity identity_;
    FileAccessIntent intent_;
    FileAccessResult result_;
    std::atomic<bool> closed_{false};
    bool prepared_ = false, initialized_ = false, pending_ = false, authorized_ = false, veto_ = false, fatal_ = false;
    bool open_known_ = true, opened_ = false, statistics_ = false, user_ = false, session_ = false, source_released_ = true;
    std::string error_;
    mutable std::mutex mutex_;
    struct BorrowState {
        FileAccessBorrowBinding binding;
        FileAccessBorrowObserver observer;
        bool active = false, returned = false, admitted = false;
        std::atomic<bool> released{false};
        std::vector<uint8_t> exit;
        std::shared_ptr<ControlCleanupFileAccessScopeJournal> scope;
    };
    std::map<std::string, std::shared_ptr<BorrowState>> borrows_;
    class Borrow final : public IOriginalFileAccessBorrow {
        std::shared_ptr<FileAccessOwner> owner_;
        std::shared_ptr<BorrowState> state_;
    public:
        bool belongs_to(const FileAccessOwner* owner)const{return owner_.get()==owner;}
        Borrow(std::shared_ptr<FileAccessOwner> owner, std::shared_ptr<BorrowState> state) : owner_(std::move(owner)), state_(std::move(state)) {}
        const FileAccessBorrowBinding& binding() const override { return state_->binding; }
        bool ready() const override { std::unique_lock lock(owner_->mutex_, std::try_to_lock); return lock.owns_lock() && state_->admitted && state_->active &&
            !state_->released && !owner_->closed_ && !owner_->pending_ && !owner_->fatal_; }
        bool released() const override { return state_->released; }
        bool attach_scope(const std::shared_ptr<ControlCleanupFileAccessScopeJournal>& scope) override {
            std::lock_guard lock(owner_->mutex_);if(!scope||state_->scope||scope->binding().borrow!=state_->binding||!state_->admitted||!state_->active||owner_->closed_||owner_->pending_)return false;
            state_->scope=scope;return true;
        }
        bool finish(std::string* error) override {
            if (error) error->clear(); std::unique_lock lock(owner_->mutex_, std::try_to_lock);
            if (!lock.owns_lock()) { if (error) *error = "original access operation is still in flight"; return false; }
            if (owner_->pending_) { owner_->closed_ = true; if (!owner_->recover()) { if (error) *error = owner_->error_; return false; } }
            const bool done = owner_->finish_borrow(*state_); if (!done && error) *error = owner_->error_; return done;
        }
    };
    uint64_t active_borrows() const { return static_cast<uint64_t>(std::count_if(borrows_.begin(), borrows_.end(), [](const auto& p) { return p.second->active; })); }
    FileAccessCleanupStatus status_locked() const {
        FileAccessCleanupStatus s; s.object = observer_.object; s.observed = true; s.sequence = sequence_; s.handle = owned_; s.identity = identity_;
        s.ordinary_closed = closed_; s.effects_known = !pending_ && !fatal_; s.open_known = open_known_; s.opened = opened_;
        s.statistics_known = statistics_; s.user_known = user_; s.session_known = session_; s.initialized = initialized_;
        s.token_closed = !owned_; s.source_released = source_released_ && !source_; s.borrows = active_borrows(); s.error = error_; return s;
    }
    FileAccessResult native(const FileAccessIntent& i) {
        FileAccessResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle;
        if (i.api == FileAccessApi::ReleaseSource) {
            source_.reset(); source_released_ = true; r.executed = 1; r.values[0] = 1; return r;
        }
        r.borrow = i.borrow;
        if (i.api == FileAccessApi::Borrow || i.api == FileAccessApi::ReturnBorrow) {
            r.executed = 1; r.values[0] = 1; r.identity = i.borrow->identity;
            if (i.api == FileAccessApi::ReturnBorrow) r.exit_evidence = borrows_.at(i.borrow->object)->exit;
            return r;
        }
        if (api_) if (auto result = api_(i)) return *result;
        if (i.api == FileAccessApi::Statistics || i.api == FileAccessApi::Revalidate ||
            i.api == FileAccessApi::User || i.api == FileAccessApi::Session) return detail::query_original_access(i);
        r.executed = 1;
        switch (i.api) {
        case FileAccessApi::OpenProcess: case FileAccessApi::Duplicate: {
            HANDLE owned = nullptr;
            r.values[0] = i.api == FileAccessApi::OpenProcess ? OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &owned) :
                DuplicateHandle(GetCurrentProcess(), handle(i.handle), GetCurrentProcess(), &owned, 0, FALSE, DUPLICATE_SAME_ACCESS);
            r.errors[0] = r.values[0] ? 0 : GetLastError(); r.handle = r.values[0] ? bits(owned) : 0; break;
        }
        case FileAccessApi::Close: r.values[0] = CloseHandle(handle(i.handle)); r.errors[0] = r.values[0] ? 0 : GetLastError(); break;
        default: break;
        } return r;
    }
    void apply(const FileAccessResult& r) {
        if (r.sequence != sequence_ || r.api != intent_.api || r.borrow != intent_.borrow ||
            ((r.api != FileAccessApi::OpenProcess && r.api != FileAccessApi::Duplicate) && r.handle != intent_.handle)) {
            fatal_ = true; error_ = "access result changed its original API/sequence/handle"; return;
        }
        switch (r.api) {
        case FileAccessApi::OpenProcess: case FileAccessApi::Duplicate:
            open_known_ = true; opened_ = r.values[0] != 0; owned_ = opened_ ? r.handle : 0;
            if (opened_ && (!owned_ || owned_ == UINT64_MAX || owned_ == preparation_.source)) { fatal_ = true; error_ = "access acquisition returned a reused or invalid original handle"; } break;
        case FileAccessApi::Statistics: statistics_ = r.values[0] && r.returned == sizeof(TOKEN_STATISTICS) && token_statistics(r.identity);
            if (statistics_) { const auto sid = identity_.sid; const auto session = identity_.session; identity_ = r.identity; identity_.sid = sid; identity_.session = session; } break;
        case FileAccessApi::User: user_ = r.executed == 7 && r.values[1] && r.values[2] && sid_text(r.identity.sid); if (user_) identity_.sid = r.identity.sid; break;
        case FileAccessApi::Session:
            session_ = r.values[0] && r.returned == sizeof(DWORD); if (session_) identity_.session = r.identity.session;
            initialized_ = statistics_ && user_ && session_ && valid_file_access_identity(identity_) &&
                (preparation_.supplied || (identity_.type == TokenPrimary && identity_.sid == preparation_.process.sid && identity_.session == preparation_.process.session)); break;
        case FileAccessApi::Close: if (r.values[0]) owned_ = 0; break;
        case FileAccessApi::ReleaseSource: if (r.values[0] && source_) { fatal_ = true; error_ = "original access reference remains despite release observation"; } break;
        case FileAccessApi::Revalidate: {
            auto checked = r.identity; checked.sid = identity_.sid; checked.session = identity_.session;
            if (!r.values[0] || r.returned != sizeof(TOKEN_STATISTICS) || checked != identity_) {
                closed_ = true; error_ = "original token identity changed or could not be revalidated before borrowing"; return;
            } break;
        }
        case FileAccessApi::Borrow: if (r.values[0]) borrows_.at(r.borrow->object)->active = true; break;
        case FileAccessApi::ReturnBorrow: if (r.values[0]) { auto& s = *borrows_.at(r.borrow->object); s.active = false; s.returned = true; } break;
        }
        if (!fatal_) {
            const bool success = r.api == FileAccessApi::User ? user_ : r.api == FileAccessApi::Statistics ? statistics_ : r.api == FileAccessApi::Session ? session_ : r.values[0] != 0;
            error_ = success ? std::string{} : "original access operation failed (error " + std::to_string(r.errors[r.api == FileAccessApi::User && r.executed == 7 ? 2 : r.api == FileAccessApi::User && r.executed == 3 ? 1 : 0]) + ")";
        }
    }
    bool perform(FileAccessApi api, bool cleanup, std::optional<FileAccessBorrowBinding> borrow = {}) {
        if (pending_ || fatal_ || sequence_ == UINT64_MAX || (!cleanup && closed_)) return false;
        intent_ = {observer_.object, ++sequence_, api == FileAccessApi::Duplicate || api == FileAccessApi::ReleaseSource ? preparation_.source :
            api == FileAccessApi::OpenProcess ? 0 : owned_, api, cleanup, std::move(borrow)};
        if (api == FileAccessApi::OpenProcess || api == FileAccessApi::Duplicate) open_known_ = false;
        result_ = {}; pending_ = true; authorized_ = veto_ = false;
        try { authorized_ = observer_.prepare(intent_); } catch (...) {}
        if (!authorized_) {
            try { veto_ = observer_.not_submitted(intent_); } catch (...) {}
            if (veto_ && (api == FileAccessApi::OpenProcess || api == FileAccessApi::Duplicate)) open_known_ = true;
            closed_ = true; error_ = "original access API was not submitted; retain its exact intent"; return false;
        }
        result_ = native(intent_); apply(result_); if (fatal_) return false;
        bool saved = false; try { saved = observer_.complete(result_); } catch (...) {}
        if (!saved) { closed_ = true; error_ = "original access return was not acknowledged"; return false; }
        pending_ = false;
        if (api == FileAccessApi::ReturnBorrow) borrows_.at(intent_.borrow->object)->released = true;
        return error_.empty();
    }
    bool recover() {
        FileAccessRecovery recovery = FileAccessRecovery::Blocked; try { recovery = observer_.recover_cleanup(sequence_); } catch (...) {}
        if (recovery == FileAccessRecovery::Blocked) return false;
        if (recovery == FileAccessRecovery::NoPreparation) { if (sequence_ || owned_ || pending_) return false; prepared_ = false; error_.clear(); return true; }
        prepared_ = true;
        if (pending_) {
            if (!veto_ && !authorized_) return false;
            if (!veto_) { bool saved = false; try { saved = observer_.complete(result_); } catch (...) {} if (!saved) return false; }
            pending_ = false;
        }
        for (const auto& [id, s] : borrows_) if (s->returned || !s->active) s->released = true;
        error_.clear(); return !fatal_;
    }
    bool finish_borrow(BorrowState& s) {
        if (s.released) return true;
        if (pending_ || fatal_) return false;
        if (!s.active) { s.released = true; return true; }
        if(s.scope&&!s.scope->verified()){error_="original thread access scope has not proved restoration and exit";return false;}
        if (s.exit.empty()) { try { s.exit = s.observer.exit_evidence(); } catch (...) {} }
        if (s.exit.empty() || s.exit.size() > kFileAccessExitEvidenceLimit) { error_ = "original access call has no acknowledged durable exit"; return false; }
        return perform(FileAccessApi::ReturnBorrow, closed_, s.binding);
    }
public:
    FileAccessOwner(std::shared_ptr<void> source, FileAccessObserver o, FileAccessApiProvider api) : observer_(std::move(o)), api_(std::move(api)), source_(std::move(source)) {
        source_released_ = !source_;
    }
    ~FileAccessOwner() { if (owned_) CloseHandle(handle(owned_)); }
    void initialize(std::string* error) {
        std::lock_guard lock(mutex_); ControlCleanupContext process;
        const auto stop = [&] { if (error) *error = error_; };
        if (closed_ || !capture_control_cleanup_process(process, &error_)) { stop(); return; }
        preparation_ = {observer_.object, {process.process_id, process.os_session_id, process.process_created, process.store.owner_sid}, source_ ? bits(source_.get()) : 0, bool(source_)};
        try { prepared_ = observer_.prepare_owner(preparation_); } catch (...) {}
        if (!prepared_) { closed_ = true; error_ = "original access preparation was not acknowledged"; stop(); return; }
        if (!perform(source_ ? FileAccessApi::Duplicate : FileAccessApi::OpenProcess, false) || !opened_ ||
            !perform(FileAccessApi::Statistics, false) || !perform(FileAccessApi::User, false) || !perform(FileAccessApi::Session, false)) { stop(); return; }
        initialized_ = statistics_ && user_ && session_ && valid_file_access_identity(identity_) &&
            (preparation_.supplied || (identity_.type == TokenPrimary && identity_.sid == preparation_.process.sid && identity_.session == preparation_.process.session));
        if (!initialized_) error_ = "access identity does not describe its original token acquisition"; stop();
    }
    bool ready() const override { std::lock_guard lock(mutex_); return initialized_ && !closed_ && !pending_ && !fatal_ && owned_; }
    bool owns_borrow(const std::shared_ptr<IOriginalFileAccessBorrow>& value)const override{const auto original=std::dynamic_pointer_cast<Borrow>(value);return original&&original->belongs_to(this);}
    std::shared_ptr<IOriginalFileAccessBorrow> borrow_call(FileAccessBorrowObserver observer, std::string* error) override {
        if (error) error->clear(); std::lock_guard lock(mutex_);
        if (!initialized_ || closed_ || pending_ || fatal_ || !owned_ || !valid_cleanup_barrier_ref(observer.call) || !observer.exit_evidence || borrows_.size() >= 64 ||
            std::any_of(borrows_.begin(), borrows_.end(), [&](const auto& p) { return p.second->binding.call == observer.call; })) {
            if (error) *error = "original token/call borrow is unavailable, repeated or closed"; return {};
        }
        auto state = std::make_shared<BorrowState>(); state->binding = {generate_control_cleanup_id(), observer_.object, observer.call, owned_, identity_};
        std::vector<uint8_t> checked; if (!encode_file_access_borrow(state->binding, checked, error)) return {};
        state->observer = std::move(observer); borrows_.emplace(state->binding.object, state);
        auto lease = std::make_shared<Borrow>(shared_from_this(), state);
        if (perform(FileAccessApi::Revalidate, false, state->binding) && perform(FileAccessApi::Borrow, false, state->binding) && !closed_)
            state->admitted = true;
        if (!state->admitted && error) *error = error_; return lease;
    }
    void close_admission() override { closed_ = true; }
    FileAccessCleanupStatus status() const override {
        std::unique_lock lock(mutex_, std::try_to_lock); if (lock.owns_lock()) return status_locked();
        FileAccessCleanupStatus s; s.object = observer_.object; s.observed = true; s.ordinary_closed = closed_; s.calling = true; return s;
    }
    FileAccessCleanupStatus cleanup() override {
        close_admission(); std::unique_lock lock(mutex_, std::try_to_lock); if (!lock.owns_lock()) return status();
        if (!recover()) return status_locked();
        for (const auto& [id, s] : borrows_) if (!finish_borrow(*s)) return status_locked();
        if (owned_ && (!perform(FileAccessApi::Close, true) || owned_)) return status_locked();
        if (source_ || !source_released_) {
            if (prepared_) { if (!perform(FileAccessApi::ReleaseSource, true)) return status_locked(); }
            else { source_.reset(); source_released_ = true; }
        }
        error_.clear(); return status_locked();
    }
};
}
bool valid_file_access_identity(const FileAccessIdentity& id) { return token_statistics(id) && id.session != UINT32_MAX && sid_text(id.sid); }
std::shared_ptr<IObservedFileAccess> create_observed_file_access(std::shared_ptr<void> source, FileAccessObserver observer,
    std::string* error, FileAccessApiProvider api) {
    if (error) error->clear();
    if (observer.object.empty() || !observer.retain_original || !observer.prepare_owner || !observer.prepare || !observer.not_submitted || !observer.complete || !observer.recover_cleanup ||
        (source && bits(source.get()) == UINT64_MAX)) { if (error) *error = "access factory lacks its original token owner and durable callbacks"; return {}; }
    auto original = std::make_shared<FileAccessOwner>(std::move(source), observer, std::move(api)); bool retained = false;
    try { retained = observer.retain_original(original); } catch (...) {}
    if (!retained) { if (error) *error = "original access owner retention was not acknowledged"; return {}; }
    try { original->initialize(error); } catch (...) { if (error) *error = "original access initialization failed; retain its token obligation"; }
    return original;
}
} // namespace chast
