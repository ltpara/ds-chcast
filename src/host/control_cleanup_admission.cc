#include "chast/control_cleanup_admission.h"
#include "chast/control_cleanup_directory_borrow.h"
#include "block_input_owner.h"

#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <atomic>
#include <tuple>
#include <openssl/sha.h>
#include "chast/access_ticket.h"
#include "chast/control_cleanup_file_tree_recovery.h"
#include "chast/control_cleanup_file_source_recovery.h"

namespace chast {
namespace {
using Kind = ControlCleanupResourceKind;
using Bytes = std::vector<uint8_t>;
constexpr Kind application_kinds[] = {Kind::BlockInput, Kind::Clipboard, Kind::ClipboardStaging,
    Kind::Media, Kind::FileReceive, Kind::FileSource, Kind::Recording, Kind::Elevation,
    Kind::Display, Kind::Wallpaper, Kind::Power};
uint64_t resource_id(Kind kind) {
    return kind == Kind::Transport ? 1 : kind == Kind::Input ? 2 : 16 + static_cast<uint8_t>(kind);
}
Error failure(const std::string& error) {
    return Error(Status::Unavailable, error.empty() ? "durable cleanup operation failed" : error);
}
bool application_kind(Kind kind) {
    return std::find(std::begin(application_kinds), std::end(application_kinds), kind) != std::end(application_kinds);
}
void number(Bytes& data, uint64_t value) {
    for (size_t i = 0; i != 8; ++i) data.push_back(static_cast<uint8_t>(value >> (8 * i)));
}
std::string hex_bytes(const uint8_t* data, size_t size) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        result.push_back(digits[data[i] >> 4]);
        result.push_back(digits[data[i] & 0x0f]);
    }
    return result;
}
std::string revision_hex(const std::array<uint8_t, 32>& revision) {
    return hex_bytes(revision.data(), revision.size());
}
std::string resource_evidence_digest(const ControlCleanupResource& resource) {
    Bytes evidence{'C','R','E','1'};
    number(evidence, resource.id);
    number(evidence, static_cast<uint8_t>(resource.kind));
    number(evidence, static_cast<uint8_t>(resource.disposition));
    number(evidence, resource.effect_pending ? 1 : 0);
    number(evidence, resource.effect_not_submitted ? 1 : 0);
    number(evidence, resource.effect_sequence);
    number(evidence, resource.cleanup_records_remaining);
    for (const auto* field : {&resource.prepared, &resource.effect_intent,
                              &resource.effect_result, &resource.retirement_evidence}) {
        number(evidence, field->size());
        evidence.insert(evidence.end(), field->begin(), field->end());
    }
    number(evidence, resource.recovery_session.size());
    evidence.insert(evidence.end(), resource.recovery_session.begin(), resource.recovery_session.end());
    std::array<uint8_t, SHA256_DIGEST_LENGTH> digest{};
    SHA256(evidence.data(), evidence.size(), digest.data());
    return hex_bytes(digest.data(), digest.size());
}
Bytes transport_evidence(const QuicTransportCleanupStatus& s) {
    Bytes b{'C', 'T', 'P', '1'};
    for (bool v : {s.started, s.permissions_closed, s.connection_closed, s.callbacks_drained,
            s.streams_closed, s.graceful_shutdown_observed}) b.push_back(v);
    number(b, s.pending_sends); number(b, s.pending_send_bytes); number(b, s.pending_datagrams);
    return b;
}
const ControlCleanupSession* find_session(const std::vector<ControlCleanupSession>& sessions, const std::string& id) {
    const auto found = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context.session_id == id; });
    return found == sessions.end() ? nullptr : &*found;
}
}

struct ControlCleanupAdmission::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    mutable std::mutex mutex;
    std::shared_ptr<ControlCleanupInputJournal> input;
    bool application_started = false, retiring = false, done = false;
    bool input_observed = false, transport_observed = false;
    InputCleanupStatus input_status;
    QuicTransportCleanupStatus transport_status;
    std::function<InputCleanupStatus()> input_retry;
    std::map<Kind, std::function<ControlCleanupProof()>> proofs;
    std::map<Kind, ControlCleanupProof> completed;
    struct PowerOwner {
        std::shared_ptr<ControlCleanupPowerJournal> journal;
        std::shared_ptr<ISessionPowerRequest> backend;
        std::shared_ptr<ISessionPowerRequest> rejected;
        bool protocol_failed = false;
    };
    std::map<uint64_t, PowerOwner> power_owners;
    struct BlockOwner { std::shared_ptr<ControlCleanupBlockInputJournal> journal; std::shared_ptr<BlockInputOwner> backend; };
    std::map<uint64_t, BlockOwner> block_owners;
    struct WallpaperBase : std::enable_shared_from_this<WallpaperBase> {
        std::shared_ptr<ControlCleanupWallpaperJournal> journal;
        std::shared_ptr<IObservedWallpaperRemoval> backend, rejected;
        std::shared_ptr<IControlCleanupWallpaperLeaseOwner> shared_owner;
        std::mutex mutex;
        std::atomic<bool> scheduled{false}, protocol_failed{false};
        std::shared_ptr<IObservedWallpaperRemoval> original() { std::lock_guard lock(mutex); return backend; }
        bool retain(std::shared_ptr<IObservedWallpaperRemoval> value) {
            std::lock_guard lock(mutex);
            if (backend || !journal->bind_original()) return false;
            backend = std::move(value); return true;
        }
        bool accept(const std::shared_ptr<IObservedWallpaperRemoval>& value, std::string* error) {
            std::lock_guard lock(mutex);
            if (value && value != backend) {
                rejected = value; protocol_failed = true;
                if (error) *error = "wallpaper factory returned a backend not retained by its original admission"; return false;
            }
            return true;
        }
        bool attach(const std::shared_ptr<IControlCleanupWallpaperLeaseOwner>& owner) {
            std::lock_guard lock(mutex);
            if (shared_owner || owner->baseline_backend() != backend || owner->baseline_journal() != journal) return false;
            shared_owner = owner; return true;
        }
        void close() { const auto value = original(); if (value) value->close_admission(); }
        void retry() {
            std::shared_ptr<IObservedWallpaperRemoval> value; std::shared_ptr<IControlCleanupWallpaperLeaseOwner> scope;
            { std::lock_guard lock(mutex); value = backend; scope = shared_owner; }
            std::string error;
            if (!value) { if (!protocol_failed) journal->retire_unused(&error); return; }
            if (scope) { journal->complete_retirement(scope->poll_baseline_cleanup(), &error); return; }
            // A failed factory may have changed the desktop without publishing
            // any lease. Keep that original backend on an independent runner.
            if (!scheduled.exchange(true)) {
                try { std::thread([self = shared_from_this(), value] {
                    try { std::string failure; self->journal->complete_retirement(value->durable_cleanup(), &failure); } catch (...) {}
                    self->scheduled = false;
                }).detach(); } catch (...) { scheduled = false; }
            }
        }
    };
    std::map<uint64_t, std::shared_ptr<WallpaperBase>> wallpaper_bases;
    struct WallpaperLease { std::shared_ptr<ControlCleanupWallpaperLeaseJournal> journal; std::shared_ptr<IControlCleanupWallpaperLeaseOwner> backend; };
    std::map<uint64_t, WallpaperLease> wallpaper_leases;
    template<class Journal, class Backend>
    struct FileResourceOwner : std::enable_shared_from_this<FileResourceOwner<Journal, Backend>> {
        Kind kind = Kind::ClipboardStaging;
        std::shared_ptr<Journal> journal;
        std::shared_ptr<Backend> backend, rejected;
        // The clipboard staging generation this object belongs to. It lets a
        // replaced list retire its own tree while the session stays online.
        std::shared_ptr<ControlCleanupBarrierJournal> staging_generation;
        std::mutex mutex;
        std::atomic<bool> scheduled{false}, protocol_failed{false};
        std::shared_ptr<Backend> original() { std::lock_guard lock(mutex); return backend; }
        bool retain(std::shared_ptr<Backend> value) {
            std::lock_guard lock(mutex);
            if (!value || backend || !journal->bind_original()) return false;
            backend = std::move(value); return true;
        }
        bool accept(const std::shared_ptr<Backend>& value, std::string* error) {
            std::lock_guard lock(mutex);
            if (value && value != backend) {
                rejected = value; protocol_failed = true;
                if (error) *error = "file/directory factory returned a backend not retained by its original admission"; return false;
            }
            return true;
        }
        void close() { std::lock_guard lock(mutex); if (backend) backend->close_admission(); }
        void release_if_verified() {
            if (!journal->verified()) return;
            std::lock_guard lock(mutex);
            backend.reset();
        }
        void retry() {
            std::shared_ptr<Backend> value;
            { std::lock_guard lock(mutex); value = backend; }
            std::string error;
            if (!value) { journal->retire_unused(&error); return; }
            // Filesystem calls may block. One retained runner per original
            // owner leaves other admissions and resources free to recover.
            if (!scheduled.exchange(true)) {
                try { std::thread([self = this->shared_from_this(), value] {
                    try { std::string failure; self->journal->complete_retirement(value->cleanup(), &failure); } catch (...) {}
                    self->scheduled = false;
                }).detach(); } catch (...) { scheduled = false; }
            }
        }
    };
    using DirectoryOwner = FileResourceOwner<ControlCleanupDirectoryJournal, IObservedDirectory>;
    using FileOwner = FileResourceOwner<ControlCleanupFileJournal, IObservedFileObject>;
    using AccessOwner = FileResourceOwner<ControlCleanupFileAccessJournal, IObservedFileAccess>;
    using AccessScopeOwner = FileResourceOwner<ControlCleanupFileAccessScopeJournal, IObservedFileAccessScope>;
    std::map<uint64_t, std::shared_ptr<DirectoryOwner>> directories;
    std::map<uint64_t, std::shared_ptr<FileOwner>> files;
    std::map<uint64_t, std::shared_ptr<AccessOwner>> accesses;
    std::map<uint64_t, std::shared_ptr<AccessScopeOwner>> access_scopes;
    std::map<uint64_t, uint64_t> access_scope_restores;
    std::map<uint64_t, std::pair<Kind, std::shared_ptr<ControlCleanupDirectoryBorrowJournal>>> borrows;
    std::map<uint64_t, std::pair<Kind, std::shared_ptr<ControlCleanupBarrierJournal>>> barriers;
    struct ReceiveOwner : std::enable_shared_from_this<ReceiveOwner> {
        std::shared_ptr<ControlCleanupReceiveJournal> journal;
        std::shared_ptr<ControlCleanupBarrierJournal> staging_generation;
        std::atomic<bool> scheduled{false};
        void retry() {
            if (journal->verified()) return;
            if (!scheduled.exchange(true)) { try { std::thread([self = shared_from_this()] {
                try { self->journal->retry_original(); } catch (...) {} self->scheduled = false;
            }).detach(); } catch (...) { scheduled = false; } }
            std::string error; journal->poll(&error);
        }
    };
    std::map<uint64_t, std::shared_ptr<ReceiveOwner>> receives;
    // One replaced clipboard staging list. The generation keeps only the exact
    // objects it created, so its own cleanup never waits for the whole session
    // and never touches another generation's tree.
    struct RetiringTree {
        std::shared_ptr<ControlCleanupBarrierJournal> barrier;
        std::vector<std::shared_ptr<ReceiveOwner>> receives;
        std::vector<std::shared_ptr<DirectoryOwner>> directories;
        std::vector<std::shared_ptr<FileOwner>> files;
    };
    std::map<uint64_t, std::shared_ptr<RetiringTree>> retiring_trees;
    // retry() reaches the same receivers and journals from the owner's own
    // coordinator and from a generation reader, so exactly one driver may run
    // at a time. Lock order stays drive_mutex before mutex everywhere.
    mutable std::mutex drive_mutex;
    // Drives one retired generation to its own terminal proofs. The barrier is
    // polled first: a child cleanup intent is only authorized once the
    // generation's original lifetime proof is durable.
    void drive(const RetiringTree& tree) const {
        std::string error;
        tree.barrier->poll(&error);
        for (const auto& receive : tree.receives) receive->retry();
        for (const auto& directory : tree.directories) {
            if (!directory->journal->verified()) { try { directory->retry(); } catch (...) {} }
            directory->release_if_verified();
        }
        for (const auto& file : tree.files) {
            if (!file->journal->verified()) { try { file->retry(); } catch (...) {} }
            file->release_if_verified();
        }
    }
    FileCleanupStatus generation_status(const RetiringTree& tree) const {
        FileCleanupStatus status;
        status.resource = "clipboard_staging";
        status.name = "clipboard file tree";
        status.observed = true;
        // The generation was retired before this reader existed, so its
        // members were already sealed: no further call can join it.
        status.cleanup_requested = true;
        status.retryable = true;
        const bool barrier_done = tree.barrier->verified();
        bool receives_done = true, directories_done = true, files_done = true;
        size_t pending = barrier_done ? 0 : 1;
        for (const auto& receive : tree.receives) {
            const bool member_done = receive->journal->verified();
            receives_done &= member_done;
            pending += !member_done;
        }
        for (const auto& directory : tree.directories) {
            const bool member_done = directory->journal->verified();
            directories_done &= member_done;
            pending += !member_done;
        }
        for (const auto& file : tree.files) {
            const bool member_done = file->journal->verified();
            files_done &= member_done;
            pending += !member_done;
        }
        // The barrier is the durable observation that the original receive
        // calls and clipboard publication callback have drained. Keep the
        // aggregate status truthful while that callback is still running; the
        // deleted artifacts alone do not prove that the owner has let go.
        status.calls_drained = barrier_done;
        status.file_closed = files_done;
        status.hash_closed = receives_done;
        status.worker_joined = barrier_done && receives_done;
        status.access_released = directories_done && files_done && receives_done;
        status.in_progress = pending != 0;
        status.artifacts_resolved = !status.in_progress;
        // A retired staging generation is deleted, never preserved: there is no
        // published original to keep and no source object to resume.
        status.disposition = status.artifacts_resolved ? FileCleanupDisposition::Removed : FileCleanupDisposition::Unknown;
        return status;
    }
    struct SourceOwner : std::enable_shared_from_this<SourceOwner> {
        std::shared_ptr<ControlCleanupSourceJournal> journal;
        std::atomic<bool> scheduled{false};
        void retry() {
            if (journal->verified()) return;
            if (!scheduled.exchange(true)) { try { std::thread([self = shared_from_this()] {
                try { std::string error; self->journal->retry(&error); } catch (...) {} self->scheduled = false;
            }).detach(); } catch (...) { scheduled = false; } }
        }
    };
    std::map<uint64_t, std::shared_ptr<SourceOwner>> sources;
    bool wallpaper_attempted = false, wallpaper_baseline_attempted = false;
    bool block_attempted = false;
    bool power_attempted = false;
    uint64_t next_resource_id = 64;
    template<class Journal, class Observer>
    bool bind_tree_parent(const std::weak_ptr<ControlCleanupAdmission>& admission, const std::shared_ptr<Journal>& child,
        Observer& observer, const std::shared_ptr<ControlCleanupDirectoryJournal>& parent, Kind kind, DirectoryChildKind child_kind, std::string* error) {
        if (!parent) return true;
        const auto found = std::find_if(directories.begin(), directories.end(), [&](const auto& pair) { return pair.second->journal == parent && pair.second->kind == kind; });
        if (found == directories.end() || next_resource_id == UINT64_MAX) { if (error) *error = "child resource has no original parent in this admission/scope"; return false; }
        const auto parent_owner = found->second; const auto backend = parent_owner->original();
        auto lease = ControlCleanupDirectoryBorrowJournal::allocate(journal, context, next_resource_id++, kind, parent->resource_id(), parent->object_id(),
            {child->resource_id(), child->object_id(), child_kind}, error);
        if (!lease || !child->attach_parent_plan(lease)) return false;
        borrows.emplace(lease->resource_id(), std::make_pair(kind, lease));
        if (!backend || !backend->watch_borrow(lease) || !parent->register_borrow(lease)) { if (error) *error = "original parent cannot register this child lease"; return false; }
        observer.borrow_parent = [admission, parent_owner, parent, child, lease, child_kind](std::string* error) {
            const auto owner = admission.lock(); if (!owner) return std::shared_ptr<IOriginalDirectoryBorrow>{};
            { std::lock_guard lock(owner->impl_->mutex); if (owner->impl_->retiring) return std::shared_ptr<IOriginalDirectoryBorrow>{}; }
            DirectoryBorrowObserver o; o.resource = lease->resource_id(); o.object = lease->object_id(); o.parent_resource = parent->resource_id();
            o.child = {child->resource_id(), child->object_id(), child_kind};
            o.prepare = [parent, lease](const auto& binding) { return parent->authorize_borrow(binding) && lease->prepare(binding); };
            o.complete = [child, lease](const auto& binding) { return child->native_verified() && lease->complete(binding); };
            const auto original = parent_owner->original();
            auto borrow = original ? original->borrow_child(std::move(o), error) : std::shared_ptr<IOriginalDirectoryBorrow>{};
            if (borrow && !child->attach_parent(borrow)) { borrow->finish(nullptr); if (error) *error = "child journal did not retain its original parent borrow"; return std::shared_ptr<IOriginalDirectoryBorrow>{}; }
            return borrow;
        };
        return true;
    }

    bool reconcile(std::string* error) {
        return !journal->requires_reopen() || journal->reconcile(error);
    }
};
ControlCleanupAdmission::ControlCleanupAdmission(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ControlCleanupAdmission::~ControlCleanupAdmission() = default;
const ControlCleanupContext& ControlCleanupAdmission::context() const { return impl_->context; }

Error ControlCleanupAdmission::prepare(bool use_input) {
    std::lock_guard lock(impl_->mutex);
    std::string error;
    if (!impl_->journal->begin(impl_->context, &error)) return failure(error);
    const auto prepare = [&](Kind kind, Bytes data) {
        return impl_->journal->prepare(impl_->context.session_id, resource_id(kind), kind, data, &error);
    };
    if (!prepare(Kind::Transport, {'C', 'T', 'S', '1'})) return failure(error);
    if (use_input) {
        impl_->input = ControlCleanupInputJournal::create(impl_->journal, impl_->context, resource_id(Kind::Input), &error);
        if (!impl_->input) return failure(error);
    } else if (!prepare(Kind::Input, {'C', 'I', 'P', '1'})) return failure(error);
    for (const auto kind : application_kinds)
        if (!prepare(kind, {'C', 'S', 'P', '1', static_cast<uint8_t>(kind)})) return failure(error);
    return Error::success();
}
InputSideEffectObserver ControlCleanupAdmission::input_observer() {
    std::lock_guard lock(impl_->mutex);
    return impl_->input ? impl_->input->observer() : InputSideEffectObserver{};
}
Error ControlCleanupAdmission::begin_application() {
    std::lock_guard lock(impl_->mutex);
    if (impl_->retiring || impl_->application_started) return failure("application scope is already begun or retiring");
    std::string error;
    if (!impl_->reconcile(&error)) return failure(error);
    // Publish every potential scope before the first power/wallpaper/media or
    // control call. A partial failure authorizes none of those calls.
    for (const auto kind : application_kinds)
        if (!impl_->journal->effect_intent(impl_->context.session_id, resource_id(kind), 1,
                {'C', 'S', 'I', '1', static_cast<uint8_t>(kind)}, &error)) return failure(error);
    impl_->application_started = true;
    return Error::success();
}
Error ControlCleanupAdmission::begin_cleanup() {
    std::lock_guard lock(impl_->mutex);
    impl_->retiring = true;
    std::string error;
    for (const auto& [id, receive] : impl_->receives) receive->journal->close_admission();
    for (const auto& [id, source] : impl_->sources) source->journal->close_admission();
    for (const auto& [id, directory] : impl_->directories) directory->close();
    for (const auto& [id, file] : impl_->files) file->close();
    for (const auto& [id, access] : impl_->accesses) access->close();
    for (const auto& [id, scope] : impl_->access_scopes) scope->close();
    for (const auto& [id, barrier] : impl_->barriers) barrier.second->seal();
    for (const auto& [id, directory] : impl_->directories)
        if (!directory->journal->begin_retirement(&error)) return failure(error);
    for (const auto& [id, file] : impl_->files)
        if (!file->journal->begin_retirement(&error)) return failure(error);
    for (const auto& [id, access] : impl_->accesses)
        if (!access->journal->begin_retirement(&error)) return failure(error);
    for (const auto& [id, scope] : impl_->access_scopes)
        if (!scope->journal->begin_retirement(&error)) return failure(error);
    for (const auto& [id, source] : impl_->sources)
        if (!source->journal->begin_retirement(&error)) return failure(error);
    for (const auto& [id, lease] : impl_->wallpaper_leases) if (lease.backend) lease.backend->close_admission();
    for (const auto& [id, base] : impl_->wallpaper_bases) {
        base->close(); if (!base->journal->begin_retirement(&error)) return failure(error);
    }
    // Close the actual owner's ordinary gate before retiring its record,
    // including a retained thread whose preparation has not published yet.
    for (const auto& [id, block] : impl_->block_owners) {
        if (block.backend) block.backend->durable_cleanup();
        if (!block.journal->begin_retirement(&error)) return failure(error);
    }
    if (!impl_->reconcile(&error)) return failure(error);
    const auto sessions = impl_->journal->sessions();
    const auto session = find_session(sessions, impl_->context.session_id);
    if (!session) return Error::success(); // preparation never published a session
    if (session->context != impl_->context) return failure("cleanup owner context changed");
    for (const auto& resource : session->resources) {
        if (impl_->receives.contains(resource.id)) continue; // save the original digest observation before retiring its logical resource
        if (impl_->sources.contains(resource.id)) continue;
        if (impl_->barriers.contains(resource.id)) continue; // pending original membership must reconcile before retirement
        if (impl_->borrows.contains(resource.id)) continue; // original child proof settles logical leases
        if (impl_->access_scopes.contains(resource.id)||impl_->access_scope_restores.contains(resource.id)) continue;
        if (const auto access = impl_->accesses.find(resource.id); access != impl_->accesses.end()) {
            if (!access->second->journal->begin_retirement(&error)) return failure(error); continue;
        }
        if (const auto file = impl_->files.find(resource.id); file != impl_->files.end()) {
            if (!file->second->journal->begin_retirement(&error)) return failure(error); continue;
        }
        if (const auto directory = impl_->directories.find(resource.id); directory != impl_->directories.end()) {
            if (!directory->second->journal->begin_retirement(&error)) return failure(error); continue;
        }
        if (const auto base = impl_->wallpaper_bases.find(resource.id); base != impl_->wallpaper_bases.end()) {
            if (!base->second->journal->begin_retirement(&error)) return failure(error); continue;
        }
        if (const auto lease = impl_->wallpaper_leases.find(resource.id); lease != impl_->wallpaper_leases.end()) {
            if (!lease->second.journal->begin_retirement(&error)) return failure(error); continue;
        }
        if (const auto block = impl_->block_owners.find(resource.id); block != impl_->block_owners.end()) {
            if (!block->second.journal->begin_retirement(&error)) return failure(error);
            continue;
        }
        if (const auto power = impl_->power_owners.find(resource.id); power != impl_->power_owners.end()) {
            if (!power->second.journal->begin_retirement(&error)) return failure(error);
            continue;
        }
        if (resource.kind == Kind::Input && impl_->input &&
            (resource.disposition == ControlCleanupDisposition::Open || resource.disposition == ControlCleanupDisposition::Retiring)) {
            if (!impl_->input->begin_retirement(&error)) return failure(error);
            continue;
        }
        if (resource.disposition != ControlCleanupDisposition::Open) continue;
        const bool ok = impl_->journal->retire(impl_->context.session_id, resource.id, &error);
        if (!ok) return failure(error);
    }
    return Error::success();
}
Error ControlCleanupAdmission::observe_cleanup(const InputCleanupStatus& input, const QuicTransportCleanupStatus& transport) {
    {
        std::lock_guard lock(impl_->mutex);
        // Once complete, freeze the original owner's observations. A later
        // connection can neither reset nor settle this owner's proof.
        if (!impl_->input_observed || !impl_->input_status.complete()) impl_->input_status = input;
        if (!impl_->transport_observed || !impl_->transport_status.complete()) impl_->transport_status = transport;
        impl_->input_observed = impl_->transport_observed = true;
    }
    const auto begun = begin_cleanup();
    return begun.ok() ? retry() : begun;
}
bool ControlCleanupAdmission::attach_resource_proof(Kind kind, std::function<ControlCleanupProof()> read) {
    if (!application_kind(kind) || !read) return false;
    std::lock_guard lock(impl_->mutex);
    if (!impl_->application_started || impl_->proofs.contains(kind) || impl_->completed.contains(kind)) return false;
    impl_->proofs.emplace(kind, std::move(read));
    return true;
}
bool ControlCleanupAdmission::prepare_power_request(bool keep_display, PowerRequestObserver& observer, std::string* error) {
    observer = {};
    std::lock_guard lock(impl_->mutex);
    if (!impl_->application_started || impl_->retiring || impl_->power_attempted || impl_->next_resource_id == UINT64_MAX) {
        if (error) *error = "power object cannot be prepared outside its original application scope";
        return false;
    }
    impl_->power_attempted = true;
    const auto id = impl_->next_resource_id++;
    auto power = ControlCleanupPowerJournal::allocate(impl_->journal, impl_->context, id, keep_display, error);
    if (!power) return false;
    impl_->power_owners.emplace(id, Impl::PowerOwner{power, {}}); // retain before the first object journal write
    if (!power->publish_preparation(error)) return false;
    observer = power->observer();
    const std::weak_ptr<ControlCleanupAdmission> original = shared_from_this();
    observer.retain_original = [original, id](std::shared_ptr<ISessionPowerRequest> backend) {
        const auto owner = original.lock(); if (!owner || !backend) return false;
        std::lock_guard lock(owner->impl_->mutex);
        const auto found = owner->impl_->power_owners.find(id);
        if (owner->impl_->retiring || found == owner->impl_->power_owners.end() || found->second.backend || !found->second.journal->bind_original()) return false;
        found->second.backend = std::move(backend); return true;
    };
    return true;
}
bool ControlCleanupAdmission::accept_power_request(const std::shared_ptr<ISessionPowerRequest>& request, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (error) error->clear();
    if (!impl_->power_attempted || impl_->power_owners.size() != 1) {
        if (error) *error = "power factory has no original object preparation";
        return false;
    }
    auto& owner = impl_->power_owners.begin()->second;
    if (request && request != owner.backend) {
        owner.protocol_failed = true; owner.rejected = request;
        if (error) *error = "power factory returned an object that was not retained by this admission";
        return false;
    }
    return true;
}
bool ControlCleanupAdmission::prepare_block_input(BlockInputObserver& observer, std::string* error) {
    observer = {}; std::lock_guard lock(impl_->mutex);
    if (!impl_->application_started || impl_->retiring || impl_->block_attempted || impl_->next_resource_id == UINT64_MAX) {
        if (error) *error = "input-block object cannot be prepared outside its original application scope"; return false;
    }
    impl_->block_attempted = true; const auto id = impl_->next_resource_id++;
    auto block = ControlCleanupBlockInputJournal::allocate(impl_->journal, impl_->context, id, error);
    if (!block) return false;
    impl_->block_owners.emplace(id, Impl::BlockOwner{block, {}});
    observer = block->observer(); const std::weak_ptr<ControlCleanupAdmission> original = shared_from_this();
    observer.retain_original = [original, id](std::shared_ptr<BlockInputOwner> backend) {
        const auto owner = original.lock(); if (!owner || !backend) return false;
        std::lock_guard lock(owner->impl_->mutex); const auto found = owner->impl_->block_owners.find(id);
        if (owner->impl_->retiring || found == owner->impl_->block_owners.end() || found->second.backend || !found->second.journal->bind_original()) return false;
        found->second.backend = std::move(backend); return true;
    };
    return true;
}
void ControlCleanupAdmission::retain_input_cleanup(std::function<InputCleanupStatus()> retry) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->input_retry) impl_->input_retry = std::move(retry);
}
bool ControlCleanupAdmission::prepare_wallpaper_lease(std::shared_ptr<ControlCleanupWallpaperLeaseJournal>& journal,
    std::function<bool(std::shared_ptr<IControlCleanupWallpaperLeaseOwner>)>& retain, std::string* error) {
    journal.reset(); retain = {}; std::lock_guard lock(impl_->mutex);
    if (!impl_->application_started || impl_->retiring || impl_->wallpaper_attempted || impl_->next_resource_id == UINT64_MAX) {
        if (error) *error = "wallpaper lease cannot be prepared outside its original application scope"; return false;
    }
    impl_->wallpaper_attempted = true; const auto id = impl_->next_resource_id++;
    auto lease = ControlCleanupWallpaperLeaseJournal::allocate(impl_->journal, impl_->context, id, error); if (!lease) return false;
    impl_->wallpaper_leases.emplace(id, Impl::WallpaperLease{lease, {}}); journal = lease;
    const std::weak_ptr<ControlCleanupAdmission> original = shared_from_this();
    retain = [original, id](auto backend) {
        const auto owner = original.lock(); if (!owner || !backend) return false;
        std::lock_guard lock(owner->impl_->mutex); const auto lease = owner->impl_->wallpaper_leases.find(id);
        if (owner->impl_->retiring || lease == owner->impl_->wallpaper_leases.end() || lease->second.backend ||
            backend->lease_journal() != lease->second.journal || !lease->second.journal->bind_original()) return false;
        lease->second.backend = backend;
        for (const auto& [base_id, base] : owner->impl_->wallpaper_bases)
            if (base->journal == backend->baseline_journal()) base->attach(backend);
        return true;
    };
    return true;
}
bool ControlCleanupAdmission::prepare_wallpaper_baseline(WallpaperObserver& observer,
    std::shared_ptr<ControlCleanupWallpaperJournal>& journal, std::string* error) {
    observer = {}; journal.reset(); std::lock_guard lock(impl_->mutex);
    if (!impl_->application_started || !impl_->wallpaper_attempted || impl_->retiring || impl_->wallpaper_baseline_attempted || impl_->next_resource_id == UINT64_MAX) {
        if (error) *error = "wallpaper baseline has no new original lease/application scope"; return false;
    }
    impl_->wallpaper_baseline_attempted = true; const auto id = impl_->next_resource_id++;
    auto base = std::make_shared<Impl::WallpaperBase>();
    base->journal = ControlCleanupWallpaperJournal::allocate(impl_->journal, impl_->context, id, error); if (!base->journal) return false;
    impl_->wallpaper_bases.emplace(id, base); journal = base->journal; observer = journal->observer();
    const std::weak_ptr<ControlCleanupAdmission> original = shared_from_this();
    observer.retain_original = [original, id](auto backend) {
        const auto owner = original.lock(); if (!owner || !backend) return false;
        std::lock_guard lock(owner->impl_->mutex); const auto base = owner->impl_->wallpaper_bases.find(id);
        return !owner->impl_->retiring && base != owner->impl_->wallpaper_bases.end() && base->second->retain(std::move(backend));
    };
    return true;
}
bool ControlCleanupAdmission::accept_wallpaper_baseline(const std::shared_ptr<ControlCleanupWallpaperJournal>& journal,
    const std::shared_ptr<IObservedWallpaperRemoval>& backend, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    for (const auto& [id, base] : impl_->wallpaper_bases) if (base->journal == journal) return base->accept(backend, error);
    if (error) *error = "wallpaper factory has no original baseline allocation"; return false;
}
bool ControlCleanupAdmission::prepare_cleanup_barrier(Kind kind, uint64_t generation, std::function<CleanupBarrierProof()> reader,
    std::shared_ptr<ControlCleanupBarrierJournal>& barrier, std::string* error) {
    barrier.reset(); if (error) error->clear(); std::lock_guard lock(impl_->mutex);
    if (!impl_->application_started || impl_->retiring || impl_->next_resource_id == UINT64_MAX) {
        if (error) *error = "lifetime barrier needs its original active admission"; return false;
    }
    const auto id = impl_->next_resource_id++;
    barrier = ControlCleanupBarrierJournal::allocate(impl_->journal, impl_->context, id, kind, generation, std::move(reader), error);
    if (!barrier) return false; impl_->barriers.emplace(id, std::make_pair(kind, barrier)); return barrier->prepare(error);
}
bool ControlCleanupAdmission::prepare_directory(Kind kind, DirectoryObserver& observer,
    std::shared_ptr<ControlCleanupDirectoryJournal>& journal, std::string* error, const std::shared_ptr<ControlCleanupDirectoryJournal>& parent,
    const std::shared_ptr<ControlCleanupBarrierJournal>& barrier, const std::wstring& child_name) {
    observer = {}; journal.reset(); if (error) error->clear(); std::lock_guard lock(impl_->mutex);
    if (!impl_->application_started || impl_->retiring || impl_->next_resource_id == UINT64_MAX ||
        (kind != Kind::ClipboardStaging && kind != Kind::FileReceive && kind != Kind::FileSource) ||
        (!child_name.empty() && (!parent || !valid_file_object_leaf(child_name)))) {
        if (error) *error = "directory object needs its live original file/staging application scope"; return false;
    }
    const auto id = impl_->next_resource_id++;
    auto directory = std::make_shared<Impl::DirectoryOwner>(); directory->kind = kind;
    directory->staging_generation = barrier;
    directory->journal = ControlCleanupDirectoryJournal::allocate(impl_->journal, impl_->context, id, kind, error);
    if (!directory->journal) return false;
    impl_->directories.emplace(id, directory); journal = directory->journal;
    if (barrier && (std::none_of(impl_->barriers.begin(), impl_->barriers.end(), [&](const auto& p) { return p.second.first == kind && p.second.second == barrier; }) ||
        !journal->attach_cleanup_barrier(barrier, error))) { if (error && error->empty()) *error = "directory barrier is not owned by this admission"; return false; }
    observer = journal->observer();
    const std::weak_ptr<ControlCleanupAdmission> original = shared_from_this();
    observer.retain_original = [original, id](auto backend) {
        const auto owner = original.lock(); if (!owner || !backend) return false;
        std::lock_guard lock(owner->impl_->mutex); const auto directory = owner->impl_->directories.find(id);
        return !owner->impl_->retiring && directory != owner->impl_->directories.end() && directory->second->retain(std::move(backend));
    };
    if (!impl_->bind_tree_parent(shared_from_this(), journal, observer, parent, kind, DirectoryChildKind::Directory, error)) return false;
    if (!child_name.empty()) {
        if (!journal->name_child(child_name, error)) return false;
        observer.child_name = child_name;
    }
    return true;
}
bool ControlCleanupAdmission::accept_directory(const std::shared_ptr<ControlCleanupDirectoryJournal>& journal,
    const std::shared_ptr<IObservedDirectory>& backend, std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex);
    for (const auto& [id, directory] : impl_->directories) if (directory->journal == journal) return directory->accept(backend, error);
    if (error) *error = "directory factory has no original object allocation"; return false;
}
bool ControlCleanupAdmission::prepare_file_object(Kind kind, FileObjectMode mode, FileObjectObserver& observer,
    std::shared_ptr<ControlCleanupFileJournal>& journal, std::string* error, const std::shared_ptr<ControlCleanupDirectoryJournal>& parent,
    const std::shared_ptr<ControlCleanupBarrierJournal>& barrier) {
    observer = {}; journal.reset(); if (error) error->clear(); std::lock_guard lock(impl_->mutex);
    if (!impl_->application_started || impl_->retiring || impl_->next_resource_id == UINT64_MAX || (mode == FileObjectMode::Staging && (!parent || !barrier))) {
        if (error) *error = "file object needs its live original application scope"; return false;
    }
    const auto id = impl_->next_resource_id++;
    auto file = std::make_shared<Impl::FileOwner>(); file->kind = kind;
    file->staging_generation = barrier;
    file->journal = ControlCleanupFileJournal::allocate(impl_->journal, impl_->context, id, kind, mode, error); if (!file->journal) return false;
    impl_->files.emplace(id, file); journal = file->journal;
    if (barrier && (std::none_of(impl_->barriers.begin(), impl_->barriers.end(), [&](const auto& p) { return p.second.first == kind && p.second.second == barrier; }) ||
        !journal->attach_cleanup_barrier(barrier, error))) { if (error && error->empty()) *error = "file barrier is not owned by this admission"; return false; }
    observer = journal->observer();
    const std::weak_ptr<ControlCleanupAdmission> original = shared_from_this();
    observer.retain_original = [original, id](auto backend) {
        const auto owner = original.lock(); if (!owner || !backend) return false;
        std::lock_guard lock(owner->impl_->mutex); const auto file = owner->impl_->files.find(id);
        return !owner->impl_->retiring && file != owner->impl_->files.end() && file->second->retain(std::move(backend));
    };
    return impl_->bind_tree_parent(shared_from_this(), journal, observer, parent, kind, DirectoryChildKind::File, error);
}
bool ControlCleanupAdmission::accept_file_object(const std::shared_ptr<ControlCleanupFileJournal>& journal,
    const std::shared_ptr<IObservedFileObject>& backend, std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex);
    for (const auto& [id, file] : impl_->files) if (file->journal == journal) return file->accept(backend, error);
    if (error) *error = "file factory has no original object allocation"; return false;
}
bool ControlCleanupAdmission::prepare_file_access(FileAccessObserver& observer, std::shared_ptr<ControlCleanupFileAccessJournal>& journal, std::string* error) {
    observer = {}; journal.reset(); if (error) error->clear(); std::lock_guard lock(impl_->mutex);
    if (!impl_->application_started || impl_->retiring || impl_->next_resource_id == UINT64_MAX) {
        if (error) *error = "file access requires its original live source application"; return false;
    }
    const auto id = impl_->next_resource_id++; auto access = std::make_shared<Impl::AccessOwner>(); access->kind = Kind::FileSource;
    access->journal = ControlCleanupFileAccessJournal::allocate(impl_->journal, impl_->context, id, error); if (!access->journal) return false;
    impl_->accesses.emplace(id, access); journal = access->journal; observer = journal->observer();
    const std::weak_ptr<ControlCleanupAdmission> original = shared_from_this();
    observer.retain_original = [original, id](auto backend) {
        const auto owner = original.lock(); if (!owner || !backend) return false;
        std::lock_guard lock(owner->impl_->mutex); const auto access = owner->impl_->accesses.find(id);
        return !owner->impl_->retiring && access != owner->impl_->accesses.end() && access->second->retain(std::move(backend));
    }; return true;
}
bool ControlCleanupAdmission::accept_file_access(const std::shared_ptr<ControlCleanupFileAccessJournal>& journal,
    const std::shared_ptr<IObservedFileAccess>& backend, std::string* error) {
    if (error) error->clear(); std::lock_guard lock(impl_->mutex);
    for (const auto& [id, access] : impl_->accesses) if (access->journal == journal) return access->accept(backend, error);
    if (error) *error = "access factory has no original token owner allocation"; return false;
}
std::shared_ptr<IOriginalFileAccessBorrow> ControlCleanupAdmission::borrow_file_access(const std::shared_ptr<ControlCleanupFileAccessJournal>& journal,
    const std::shared_ptr<IObservedFileAccess>& backend, const std::shared_ptr<ControlCleanupBarrierJournal>& barrier, std::string* error) {
    if (error) error->clear();
    {
        std::lock_guard lock(impl_->mutex);
        if (!journal || !backend || !barrier || !impl_->application_started || impl_->retiring ||
            !barrier->belongs_to(impl_->journal, impl_->context, Kind::FileSource) ||
            std::none_of(impl_->barriers.begin(), impl_->barriers.end(), [&](const auto& p) { return p.second.second == barrier; }) ||
            std::none_of(impl_->accesses.begin(), impl_->accesses.end(), [&](const auto& p) { return p.second->journal == journal && p.second->original() == backend; })) {
            if (error) *error = "access call lacks its original admission, token owner and source barrier"; return {};
        }
        if (!barrier->register_original({journal->resource_id(), journal->object_id(), CleanupBarrierMemberKind::Access}, error) ||
            !journal->register_call(barrier, error)) return {};
    }
    FileAccessBorrowObserver observer; observer.call = barrier->reference(); observer.exit_evidence = [barrier] { return barrier->evidence(); };
    // Native identity queries run outside the admission lock; retirement closes
    // this original owner's gate while unrelated resources keep making progress.
    return backend->borrow_call(std::move(observer), error);
}
bool ControlCleanupAdmission::prepare_file_access_scope(const std::shared_ptr<IOriginalFileAccessBorrow>& borrow,FileAccessScopeObserver& observer,
    std::shared_ptr<ControlCleanupFileAccessScopeJournal>& journal,std::string* error){
    observer={};journal.reset();if(error)error->clear();std::lock_guard lock(impl_->mutex);
    if(!borrow||!borrow->ready()||!impl_->application_started||impl_->retiring||impl_->next_resource_id>UINT64_MAX-2)return false;
    std::shared_ptr<Impl::AccessOwner> parent;
    for(const auto& [id,access]:impl_->accesses){const auto original=access->original();if(original&&original->owns_borrow(borrow)){parent=access;break;}}
    const auto barrier=impl_->barriers.find(borrow->binding().call.resource);
    if(!parent||barrier==impl_->barriers.end()||barrier->second.first!=Kind::FileSource||barrier->second.second->reference()!=borrow->binding().call){if(error)*error="scope has no original token borrow and call barrier";return false;}
    FileAccessScopeBinding binding;binding.resource=impl_->next_resource_id++;binding.restore_resource=impl_->next_resource_id++;binding.borrow=borrow->binding();
    binding.mode=parent->journal->default_process()?FileAccessScopeMode::Process:FileAccessScopeMode::Impersonation;
    auto owner=std::make_shared<Impl::AccessScopeOwner>();owner->kind=Kind::FileSource;
    owner->journal=ControlCleanupFileAccessScopeJournal::allocate(impl_->journal,impl_->context,binding,error);if(!owner->journal)return false;
    impl_->access_scopes.emplace(binding.resource,owner);impl_->access_scope_restores.emplace(binding.restore_resource,binding.resource);journal=owner->journal;
    if(!barrier->second.second->register_original({binding.resource,journal->object_id(),CleanupBarrierMemberKind::AccessScope},error)||
        !parent->journal->register_scope(journal,error)||!borrow->attach_scope(journal)){if(error&&error->empty())*error="original scope association was not acknowledged";return false;}
    observer=journal->observer();const auto original=weak_from_this();const auto id=binding.resource;
    observer.retain_original=[original,id](auto backend){const auto admission=original.lock();if(!admission||!backend)return false;std::lock_guard lock(admission->impl_->mutex);
        const auto found=admission->impl_->access_scopes.find(id);return !admission->impl_->retiring&&found!=admission->impl_->access_scopes.end()&&found->second->retain(std::move(backend));};return true;
}
bool ControlCleanupAdmission::accept_file_access_scope(const std::shared_ptr<ControlCleanupFileAccessScopeJournal>& journal,
    const std::shared_ptr<IObservedFileAccessScope>& backend,std::string* error){if(error)error->clear();std::lock_guard lock(impl_->mutex);
    for(const auto& [id,scope]:impl_->access_scopes)if(scope->journal==journal)return scope->accept(backend,error);if(error)*error="scope factory has no original allocation";return false;}
bool ControlCleanupAdmission::prepare_file_source(const FileSourceRequest& request,const FileAccessScopeUse& use,FileObjectObserver& observer,
    std::shared_ptr<ControlCleanupFileJournal>& file,FileSourceObserver& source_observer,std::shared_ptr<ControlCleanupSourceJournal>& source,std::string* error){
    observer={};file.reset();source_observer={};source.reset();if(error)error->clear();std::lock_guard lock(impl_->mutex);
    const auto scope=impl_->access_scopes.find(use.preparation().binding.resource);
    const auto barrier=impl_->barriers.find(use.preparation().binding.borrow.call.resource);
    if(!use.ready()||!impl_->application_started||impl_->retiring||impl_->next_resource_id>UINT64_MAX-2||scope==impl_->access_scopes.end()||
        scope->second->journal->binding()!=use.preparation().binding||barrier==impl_->barriers.end()||barrier->second.first!=Kind::FileSource||
        barrier->second.second->reference()!=use.preparation().binding.borrow.call){if(error)*error="source lacks its active original admission/access/call";return false;}
    if (!request.transfer_id || request.generation.size() != 32 ||
        !std::all_of(request.generation.begin(), request.generation.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }) || !valid_file_object_leaf(request.final_leaf)) {
        if (error) *error = "source lacks its exact safe transfer/generation/name binding";
        return false;
    }
    for (const auto& [source_id, owner] : impl_->sources) {
        (void)source_id;
        const auto& existing = owner->journal->binding().request;
        if (existing.transfer_id == request.transfer_id && existing.generation == request.generation) {
            if (error) *error = "original source already exists for this transfer/generation";
            return false;
        }
    }
    auto native=std::make_shared<Impl::FileOwner>();native->kind=Kind::FileSource;const auto id=impl_->next_resource_id++;
    native->journal=ControlCleanupFileJournal::allocate(impl_->journal,impl_->context,id,Kind::FileSource,FileObjectMode::Source,error);if(!native->journal)return false;
    impl_->files.emplace(id,native);file=native->journal;
    FileSourceBinding binding;binding.resource=impl_->next_resource_id++;binding.file_resource=id;binding.file_object=file->object_id();binding.request=request;
    binding.access=use.preparation();binding.barrier=barrier->second.second->reference();
    auto logical=std::make_shared<Impl::SourceOwner>();logical->journal=ControlCleanupSourceJournal::allocate(impl_->journal,impl_->context,binding,error);if(!logical->journal)return false;
    source=logical->journal;impl_->sources.emplace(source->binding().resource,logical);
    if(!barrier->second.second->register_original({source->binding().resource,source->binding().object,CleanupBarrierMemberKind::SourceReader},error)||
        !file->attach_cleanup_barrier(barrier->second.second,error)||!source->prepare_binding(error)||!file->attach_source(source,use,error))return false;
    observer=file->observer();const auto original=weak_from_this();
    observer.retain_original=[original,id](auto backend){const auto owner=original.lock();if(!owner||!backend)return false;std::lock_guard lock(owner->impl_->mutex);
        const auto found=owner->impl_->files.find(id);return !owner->impl_->retiring&&found!=owner->impl_->files.end()&&found->second->retain(std::move(backend));};
    source_observer=source->observer();
    source_observer.accept_file=[original,file](const auto& backend,auto* error){const auto owner=original.lock();return owner&&owner->accept_file_object(file,backend,error);};
    source_observer.native_evidence=[file,binding=source->binding()](auto& out,auto* error){return file->source_evidence(binding,out,error);};
    source_observer.native_verified=[file]{return file->native_verified();};return true;
}
bool ControlCleanupAdmission::prepare_staging_receive(const FileReceiveOfferBinding& offer, const std::shared_ptr<ControlCleanupDirectoryJournal>& parent,
    const std::shared_ptr<ControlCleanupBarrierJournal>& barrier, FileObjectObserver& file_observer, std::shared_ptr<ControlCleanupFileJournal>& file,
    FileReceiveObserver& observer, std::shared_ptr<ControlCleanupReceiveJournal>& receive, std::string* error, bool sidecar_required,
    FileObjectApiProvider sidecar_api, const std::shared_ptr<ControlCleanupDirectoryJournal>& sidecar_parent) {
    observer = {}; receive.reset(); file_observer = {}; file.reset();
    if (!parent || !barrier || (sidecar_required && !sidecar_parent) || !offer.transfer_id || offer.size > INT64_MAX || offer.generation.size() != 32 ||
        !std::all_of(offer.generation.begin(), offer.generation.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }) || !valid_file_object_leaf(offer.final_leaf)) {
        if (error) *error = "staging receive needs its original parent/barrier and exact safe offer"; return false;
    }
    if (!prepare_file_object(Kind::ClipboardStaging, FileObjectMode::Staging, file_observer, file, error, parent, barrier)) return false;
    std::lock_guard lock(impl_->mutex);
    if (impl_->retiring || impl_->next_resource_id == UINT64_MAX || std::any_of(impl_->receives.begin(), impl_->receives.end(), [&](const auto& p) {
        const auto& original = p.second->journal->binding().offer; return original.transfer_id == offer.transfer_id && original.generation == offer.generation;
    })) { if (error) *error = "original staging receive is closed or already allocated for this transfer/generation"; return false; }
    FileReceiveBinding binding; binding.resource = impl_->next_resource_id++; binding.object = generate_control_cleanup_id();
    binding.file_resource = file->resource_id(); binding.file_object = file->object_id(); binding.offer = offer; binding.barrier = barrier->reference(); binding.sidecar_required = sidecar_required;
    auto owner = std::make_shared<Impl::ReceiveOwner>(); owner->journal = ControlCleanupReceiveJournal::allocate(impl_->journal, impl_->context, binding, error);
    if (!owner->journal) return false; impl_->receives.emplace(binding.resource, owner); receive = owner->journal;
    owner->staging_generation = barrier;
    if (!file->attach_receive(receive, error)) return false;
    file_observer.receive_binding = binding; observer.binding = binding;
    observer.retain_original = [receive](auto observation) { return receive->retain_original(std::move(observation)); };
    observer.confirm_digest = [receive](auto size, const auto& digest, auto error) { return receive->confirm_digest(size, digest, error); };
    observer.confirm_checkpoint = [receive, file](const auto& checkpoint, auto error) { return receive->confirm_checkpoint(checkpoint, file, error); };
    observer.checkpoint_confirmed = [receive](const auto& checkpoint) { Bytes proof; return receive->checkpoint_evidence(checkpoint, proof); };
    struct SidecarState { std::mutex mutex; std::shared_ptr<ControlCleanupFileJournal> file; };
    const auto sidecar_state = std::make_shared<SidecarState>();
    observer.file_verified = [file, sidecar_state] { std::shared_ptr<ControlCleanupFileJournal> sidecar;
        { std::lock_guard lock(sidecar_state->mutex); sidecar = sidecar_state->file; } return file->verified() && (!sidecar || sidecar->verified()); };
    observer.file_opened = [file] { return file->native_opened(); };
    const auto original = weak_from_this(); observer.accept_file = [original, file](const auto& backend, auto error) {
        const auto admission = original.lock(); return admission && admission->accept_file_object(file, backend, error);
    };
    if (sidecar_required) observer.ensure_sidecar = [original, file, receive, sidecar_parent, barrier, sidecar_state, sidecar_api](const auto& payload, auto error) {
        const auto admission = original.lock(); FileReceiveSidecarBinding binding;
        if (!admission || !admission->accept_file_object(file, payload, error) || !file->sidecar_source(binding, error)) return false;
        FileObjectObserver observer; std::shared_ptr<ControlCleanupFileJournal> sidecar;
        const bool prepared = admission->prepare_file_object(Kind::ClipboardStaging, FileObjectMode::Staging, observer, sidecar, error, sidecar_parent, barrier);
        { std::lock_guard lock(sidecar_state->mutex); sidecar_state->file = sidecar; }
        if (!prepared || !sidecar->attach_sidecar(receive, file, binding, error)) return false;
        observer.sidecar_binding = binding; Bytes bytes;
        if (!encode_file_receive_sidecar(binding, bytes, error)) return false;
        auto backend = create_observed_child_file_object(FileObjectMode::Staging, L"", std::move(observer), error, sidecar_api);
        const auto native_error = error ? *error : std::string{}; std::string accepted_error;
        if (!admission->accept_file_object(sidecar, backend, &accepted_error) || !backend || !backend->ready()) {
            if (error) *error = !accepted_error.empty() ? accepted_error : !native_error.empty() ? native_error : "original sidecar creation remains pending"; return false;
        }
        size_t written = 0;
        if (!backend->write(bytes, written, error) || written != bytes.size() || !backend->flush(error)) {
            if (error && error->empty()) *error = "original sidecar metadata Write/Flush is unconfirmed"; return false;
        }
        return receive->confirm_sidecar(sidecar, error);
    };
    return receive->prepare(error);
}
bool ControlCleanupAdmission::retire_staging_tree(const std::shared_ptr<ControlCleanupBarrierJournal>& barrier,
    std::string* error) {
    if (error) error->clear();
    if (!barrier) { if (error) *error = "clipboard staging retirement needs its own original generation"; return false; }
    std::lock_guard lock(impl_->mutex);
    const auto found = std::find_if(impl_->barriers.begin(), impl_->barriers.end(),
        [&](const auto& pair) { return pair.second.second == barrier; });
    if (found == impl_->barriers.end() || found->second.first != Kind::ClipboardStaging) {
        if (error) *error = "clipboard staging generation is not owned by this admission"; return false;
    }
    // The replaced list is no longer reachable from the host clipboard, so no
    // further call can join it. Seal before its final observation is read.
    barrier->seal();
    auto retired = impl_->retiring_trees.find(found->first);
    if (retired == impl_->retiring_trees.end()) {
        auto tree = std::make_shared<Impl::RetiringTree>(); tree->barrier = barrier;
        for (const auto& [id, receive] : impl_->receives)
            if (receive->staging_generation == barrier) tree->receives.push_back(receive);
        for (const auto& [id, directory] : impl_->directories)
            if (directory->staging_generation == barrier) tree->directories.push_back(directory);
        for (const auto& [id, file] : impl_->files)
            if (file->staging_generation == barrier) tree->files.push_back(file);
        retired = impl_->retiring_trees.emplace(found->first, std::move(tree)).first;
    }
    // Same order as the whole-session retirement: close the original adapters
    // before their own records retire, so no late call can extend the tree.
    for (const auto& receive : retired->second->receives) receive->journal->close_admission();
    for (const auto& directory : retired->second->directories) {
        directory->close();
        if (!directory->journal->begin_retirement(error)) return false;
    }
    for (const auto& file : retired->second->files) {
        file->close();
        if (!file->journal->begin_retirement(error)) return false;
    }
    return true;
}
FileCleanupObservation ControlCleanupAdmission::observe_staging_tree(const std::shared_ptr<ControlCleanupBarrierJournal>& barrier) {
    std::shared_ptr<Impl::RetiringTree> tree;
    bool still_driving = false;
    {
        std::lock_guard lock(impl_->mutex);
        const auto found = std::find_if(impl_->retiring_trees.begin(), impl_->retiring_trees.end(),
            [&](const auto& pair) { return pair.second->barrier == barrier; });
        if (found != impl_->retiring_trees.end()) {
            tree = found->second;
            still_driving = true;
        } else if (barrier) {
            const auto owned = std::find_if(impl_->barriers.begin(), impl_->barriers.end(),
                [&](const auto& pair) { return pair.second.first == Kind::ClipboardStaging && pair.second.second == barrier; });
            if (owned != impl_->barriers.end()) {
                // Completed generations leave the active retry index. Rebuild
                // a lightweight view from the original resource owners so a
                // retained observer can still read its exact terminal state.
                tree = std::make_shared<Impl::RetiringTree>();
                tree->barrier = barrier;
                for (const auto& [id, receive] : impl_->receives)
                    if (receive->staging_generation == barrier) tree->receives.push_back(receive);
                for (const auto& [id, directory] : impl_->directories)
                    if (directory->staging_generation == barrier) tree->directories.push_back(directory);
                for (const auto& [id, file] : impl_->files)
                    if (file->staging_generation == barrier) tree->files.push_back(file);
            }
        }
    }
    if (!barrier || !tree) return {};
    const auto self = shared_from_this();
    // The read side stays cheap: it only walks this generation's own members,
    // never the session-wide tables, because it runs on every retry tick.
    return FileCleanupObservation(
        [self, tree] { return self->impl_->generation_status(*tree); },
        still_driving ? std::function<bool()>([self, tree] {
            (void)self->retry(); return self->impl_->generation_status(*tree).complete();
        }) : std::function<bool()>{});
}
Error ControlCleanupAdmission::retry() {
    std::map<Kind, std::function<ControlCleanupProof()>> readers;
    std::function<InputCleanupStatus()> input_retry;
    std::map<uint64_t, Impl::PowerOwner> powers;
    std::map<uint64_t, Impl::BlockOwner> blocks;
    std::map<uint64_t, std::shared_ptr<Impl::WallpaperBase>> wallpaper_bases;
    std::map<uint64_t, Impl::WallpaperLease> wallpaper_leases;
    std::map<uint64_t, std::shared_ptr<Impl::DirectoryOwner>> directories;
    std::map<uint64_t, std::shared_ptr<Impl::FileOwner>> files;
    std::map<uint64_t, std::shared_ptr<Impl::AccessOwner>> accesses;
    std::map<uint64_t, std::shared_ptr<Impl::AccessScopeOwner>> access_scopes;
    std::map<uint64_t, std::pair<Kind, std::shared_ptr<ControlCleanupBarrierJournal>>> barriers;
    std::map<uint64_t, std::shared_ptr<Impl::ReceiveOwner>> receives;
    std::map<uint64_t, std::shared_ptr<Impl::SourceOwner>> sources;
    std::vector<std::pair<uint64_t, std::shared_ptr<Impl::RetiringTree>>> trees;
    bool whole_session = false;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->done) return Error::success();
        whole_session = impl_->retiring;
        if (!whole_session) {
            // A replaced clipboard list is retired on its own. Nothing below
            // may publish the original owner's disposition or end its session.
            if (impl_->retiring_trees.empty()) return Error::success();
            for (const auto& [id, tree] : impl_->retiring_trees) trees.emplace_back(id, tree);
        } else {
            readers = impl_->proofs;
            powers = impl_->power_owners;
            blocks = impl_->block_owners;
            wallpaper_bases = impl_->wallpaper_bases; wallpaper_leases = impl_->wallpaper_leases;
            directories = impl_->directories;
            files = impl_->files;
            accesses = impl_->accesses;
            access_scopes = impl_->access_scopes;
            barriers = impl_->barriers;
            receives = impl_->receives;
            sources = impl_->sources;
            if (impl_->input_observed && !impl_->input_status.complete() && impl_->input_status.thread_joined)
                input_retry = impl_->input_retry;
        }
    }
    if (!whole_session) {
        std::unique_lock drive(impl_->drive_mutex, std::try_to_lock);
        if (!drive.owns_lock()) return Error::success();
        std::vector<uint64_t> completed_trees;
        for (const auto& [id, tree] : trees) {
            impl_->drive(*tree);
            if (impl_->generation_status(*tree).complete()) completed_trees.push_back(id);
        }
        if (!completed_trees.empty()) {
            std::lock_guard lock(impl_->mutex);
            for (const auto id : completed_trees) impl_->retiring_trees.erase(id);
        }
        return Error::success();
    }
    // The owner's final retirement waits for a generation driver that is still
    // inside a receiver or journal call; every step here only polls or spawns
    // one per-object runner, so the wait is bounded.
    std::unique_lock drive(impl_->drive_mutex);
    for (const auto& [id, receive] : receives) receive->retry();
    for (const auto& [id, source] : sources) source->retry();
    for (const auto& [id, barrier] : barriers) { std::string error; barrier.second->poll(&error); }
    for (const auto& [id, directory] : directories) {
        if (!directory->journal->verified()) { try { directory->retry(); } catch (...) {} }
        directory->release_if_verified();
    }
    for (const auto& [id, file] : files) {
        if (!file->journal->verified()) { try { file->retry(); } catch (...) {} }
        file->release_if_verified();
    }
    for (const auto& [id, access] : accesses)
        if (!access->journal->verified()) { try { access->retry(); } catch (...) {} }
    for(const auto& [id,scope]:access_scopes)if(!scope->journal->verified()){try{scope->retry();}catch(...){}}
    for (const auto& [id, base] : wallpaper_bases) {
        if (!base->journal->verified()) { try { base->retry(); } catch (...) {} }
    }
    for (const auto& [id, lease] : wallpaper_leases) {
        if (lease.journal->verified()) continue;
        try { std::string error;
            if (lease.backend) lease.journal->complete_retirement(lease.backend->cleanup(), &error);
            else lease.journal->retire_unused(&error);
        } catch (...) {}
    }
    if (input_retry) {
        try { const auto status = input_retry(); std::lock_guard lock(impl_->mutex); impl_->input_status = status; }
        catch (...) {} // preserve the last actual status
    }
    for (const auto& [id, power] : powers) {
        if (power.journal->verified()) continue;
        try {
            std::string error;
            if (power.backend) power.journal->complete_retirement(power.backend->cleanup(), &error);
            else if (!power.protocol_failed) power.journal->retire_unused(&error);
        } catch (...) {} // original object and its unknown API outcomes remain retained
    }
    for (const auto& [id, block] : blocks) {
        if (block.journal->verified()) continue;
        try { std::string error;
            if (block.backend) block.journal->complete_retirement(block.backend->durable_cleanup(), &error);
            else block.journal->retire_unused(&error);
        } catch (...) {} // keep the original thread and its unresolved outcome
    }
    std::map<Kind, ControlCleanupProof> observed;
    for (const auto& [kind, read] : readers) {
        try {
            auto proof = read();
            if (proof.observed && proof.complete && !proof.evidence.empty()) observed.emplace(kind, std::move(proof));
        } catch (...) {} // backend cannot turn an exception into successful cleanup
    }
    const auto begun = begin_cleanup();
    if (!begun.ok()) return begun;
    std::lock_guard lock(impl_->mutex);
    for (auto& [kind, proof] : observed) {
        impl_->completed.try_emplace(kind, std::move(proof));
        impl_->proofs.erase(kind);
    }
    std::string error;
    if (!impl_->reconcile(&error)) return failure(error);
    const auto sessions = impl_->journal->sessions();
    const auto session = find_session(sessions, impl_->context.session_id);
    if (!session) { impl_->done = true; return Error::success(); }
    if (session->context != impl_->context) return failure("cleanup context does not match the admitted owner");
    if (session->ended) { impl_->done = session->verified(); return Error::success(); }
    bool all = true;
    for (const auto& resource : session->resources) {
        if (resource.disposition == ControlCleanupDisposition::Verified) continue;
        if (resource.id >= 64) {
            if (impl_->receives.contains(resource.id)) { all = false; continue; }
            if (impl_->sources.contains(resource.id)) { all = false; continue; }
            if (impl_->accesses.contains(resource.id) && resource.kind == Kind::FileSource) { all = false; continue; }
            if((impl_->access_scopes.contains(resource.id)||impl_->access_scope_restores.contains(resource.id))&&resource.kind==Kind::FileSource){all=false;continue;}
            if (const auto barrier = impl_->barriers.find(resource.id); barrier != impl_->barriers.end() && barrier->second.first == resource.kind) { all = false; continue; }
            if (const auto borrow = impl_->borrows.find(resource.id); borrow != impl_->borrows.end() && borrow->second.first == resource.kind) { all = false; continue; }
            if (const auto file = impl_->files.find(resource.id); file != impl_->files.end() && file->second->kind == resource.kind) {
                all = false; continue;
            }
            if (const auto directory = impl_->directories.find(resource.id); directory != impl_->directories.end() && directory->second->kind == resource.kind) {
                all = false; continue;
            }
            if (resource.kind == Kind::Wallpaper && (impl_->wallpaper_bases.contains(resource.id) || impl_->wallpaper_leases.contains(resource.id))) {
                all = false; continue;
            }
            const auto block = impl_->block_owners.find(resource.id);
            if (block != impl_->block_owners.end() && resource.kind == Kind::BlockInput) { all = false; continue; }
            const auto power = impl_->power_owners.find(resource.id);
            if (power == impl_->power_owners.end() || resource.kind != Kind::Power)
                return failure("an actual resource has no original typed cleanup owner");
            // Aggregate application scope evidence must never resolve this object.
            all = false; continue;
        }
        if (resource.disposition != ControlCleanupDisposition::Retiring) { all = false; continue; }
        Bytes proof;
        if (resource.kind == Kind::Transport) {
            if (impl_->transport_observed && impl_->transport_status.complete()) proof = transport_evidence(impl_->transport_status);
        } else if (resource.kind == Kind::Input) {
            if (!impl_->input_observed || !impl_->input_status.complete()) { all = false; continue; }
            if (impl_->input) {
                if (!impl_->input->complete_retirement(impl_->input_status, &error)) return failure(error);
                continue;
            }
            // This original owner never created an injector; the observed
            // QUIC stop barrier still has to prove no pre-admission input.
            if (!resource.effect_pending && resource.effect_sequence == 0) proof = {'C', 'I', 'N', '1'};
        } else if (!impl_->application_started) {
            // begin_application never returned success, so no application
            // backend was permitted to run, even if scope intent published.
            proof = {'C', 'S', 'N', '1', static_cast<uint8_t>(resource.kind)};
        } else if (resource.kind == Kind::Wallpaper && impl_->wallpaper_attempted) {
            bool settled = true; Bytes data{'C', 'W', 'T', '2'};
            number(data, impl_->wallpaper_bases.size());
            for (const auto& [id, base] : impl_->wallpaper_bases) {
                if (base->protocol_failed || !base->journal->verified()) settled = false;
                number(data, id); const auto& nonce = base->journal->object_id(); data.insert(data.end(), nonce.begin(), nonce.end());
            }
            number(data, impl_->wallpaper_leases.size());
            for (const auto& [id, lease] : impl_->wallpaper_leases) {
                if (!lease.journal->verified()) settled = false;
                number(data, id); const auto& nonce = lease.journal->lease_id(); data.insert(data.end(), nonce.begin(), nonce.end());
            }
            if (settled) proof = std::move(data);
        } else if (resource.kind == Kind::BlockInput && impl_->block_attempted) {
            bool settled = true; Bytes data{'C', 'B', 'S', '2'};
            for (const auto& [id, block] : impl_->block_owners) {
                if (!block.journal->verified()) settled = false;
                number(data, id); const auto& object = block.journal->object_id(); data.insert(data.end(), object.begin(), object.end());
            }
            if (settled) proof = std::move(data);
        } else if (resource.kind == Kind::Power && impl_->power_attempted) {
            bool settled = true; Bytes data{'C', 'P', 'S', '2'};
            for (const auto& [id, power] : impl_->power_owners) {
                if (power.protocol_failed || !power.journal->verified()) settled = false;
                number(data, id); const auto& object = power.journal->object_id(); data.insert(data.end(), object.begin(), object.end());
            }
            if (settled) proof = std::move(data);
        } else if (const auto found = impl_->completed.find(resource.kind); found != impl_->completed.end()) {
            Bytes data{'C', 'D', 'T', '1', static_cast<uint8_t>(resource.kind)};
            size_t count = 0, file_count = 0, borrow_count = 0, barrier_count = 0, receive_count = 0, access_count = 0; bool settled = true;
            for (const auto& [id, directory] : impl_->directories) if (directory->kind == resource.kind) ++count;
            for (const auto& [id, file] : impl_->files) if (file->kind == resource.kind) ++file_count;
            for (const auto& [id, borrow] : impl_->borrows) if (borrow.first == resource.kind) ++borrow_count;
            for (const auto& [id, barrier] : impl_->barriers) if (barrier.first == resource.kind) ++barrier_count;
            if (resource.kind == Kind::ClipboardStaging) receive_count = impl_->receives.size();
            if (resource.kind == Kind::FileSource) access_count = impl_->accesses.size();
            if (file_count) data = {'C', 'F', 'T', '1', static_cast<uint8_t>(resource.kind)};
            if (borrow_count) data = {'C', 'T', 'T', '1', static_cast<uint8_t>(resource.kind)};
            if (barrier_count) data = {'C', 'T', 'T', '2', static_cast<uint8_t>(resource.kind)};
            if (receive_count) data = {'C', 'T', 'T', '3', static_cast<uint8_t>(resource.kind)};
            if (access_count) data = {'C', 'S', 'T', '1', static_cast<uint8_t>(resource.kind)};
            if(resource.kind==Kind::FileSource&&!impl_->access_scopes.empty())data={'C','S','T','2',static_cast<uint8_t>(resource.kind)};
            if(resource.kind==Kind::FileSource&&!impl_->sources.empty())data={'C','S','T','3',static_cast<uint8_t>(resource.kind)};
            if (!count && !file_count && !borrow_count && !barrier_count && !access_count) proof = found->second.evidence;
            else {
                number(data, count);
                for (const auto& [id, directory] : impl_->directories) if (directory->kind == resource.kind) {
                    if (directory->protocol_failed || !directory->journal->verified()) settled = false;
                    number(data, id); const auto& nonce = directory->journal->object_id(); data.insert(data.end(), nonce.begin(), nonce.end());
                }
                if (file_count || borrow_count || barrier_count || access_count) {
                    number(data, file_count);
                    for (const auto& [id, file] : impl_->files) if (file->kind == resource.kind) {
                        if (file->protocol_failed || !file->journal->verified()) settled = false;
                        number(data, id); const auto& nonce = file->journal->object_id(); data.insert(data.end(), nonce.begin(), nonce.end());
                    }
                }
                if (borrow_count || barrier_count) {
                    number(data, borrow_count);
                    for (const auto& [id, borrow] : impl_->borrows) if (borrow.first == resource.kind) {
                        if (!borrow.second->verified()) settled = false; number(data, id); const auto& nonce = borrow.second->object_id(); data.insert(data.end(), nonce.begin(), nonce.end());
                    }
                }
                if (barrier_count) {
                    number(data, barrier_count);
                    for (const auto& [id, barrier] : impl_->barriers) if (barrier.first == resource.kind) {
                        if (!barrier.second->verified()) settled = false; number(data, id); const auto nonce = barrier.second->reference().object; data.insert(data.end(), nonce.begin(), nonce.end());
                    }
                }
                if (receive_count) { number(data, receive_count); for (const auto& [id, receive] : impl_->receives) {
                    if (!receive->journal->verified()) settled = false; number(data, id); const auto& nonce = receive->journal->binding().object; data.insert(data.end(), nonce.begin(), nonce.end());
                } }
                if (access_count) { number(data, access_count); for (const auto& [id, access] : impl_->accesses) {
                    if (access->protocol_failed || !access->journal->verified()) settled = false;
                    number(data, id); const auto& nonce = access->journal->object_id(); data.insert(data.end(), nonce.begin(), nonce.end());
                } }
                if(resource.kind==Kind::FileSource&&!impl_->access_scopes.empty()){number(data,impl_->access_scopes.size());for(const auto& [id,scope]:impl_->access_scopes){
                    if(scope->protocol_failed||!scope->journal->verified())settled=false;number(data,id);const auto& binding=scope->journal->binding();
                    data.insert(data.end(),binding.object.begin(),binding.object.end());number(data,binding.restore_resource);data.insert(data.end(),binding.restore_object.begin(),binding.restore_object.end());}}
                if(resource.kind==Kind::FileSource&&!impl_->sources.empty()){number(data,impl_->sources.size());for(const auto& [id,source]:impl_->sources){
                    if(!source->journal->verified())settled=false;number(data,id);const auto& binding=source->journal->binding();data.insert(data.end(),binding.object.begin(),binding.object.end());}}
                number(data, found->second.evidence.size()); data.insert(data.end(), found->second.evidence.begin(), found->second.evidence.end());
                if (settled) proof = std::move(data);
            }
        }
        if (proof.empty()) { all = false; continue; }
        if (resource.effect_pending &&
            !impl_->journal->effect_result(impl_->context.session_id, resource.id, resource.effect_sequence,
                {'C', 'S', 'R', '1', static_cast<uint8_t>(resource.kind)}, &error)) return failure(error);
        if (!impl_->journal->verify(impl_->context.session_id, resource.id, proof, &error)) return failure(error);
    }
    if (all) {
        if (!impl_->journal->end(impl_->context.session_id, &error)) return failure(error);
        impl_->done = true;
    }
    return Error::success();
}
bool ControlCleanupAdmission::verified() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->done;
}

struct ControlCleanupCoordinator::Impl {
    struct Finalization {
        std::shared_ptr<ControlCleanupAdjudicationClaim> claim;
        std::weak_ptr<HostSecurity> security;
        std::function<int64_t()> clock;
        std::shared_ptr<ControlCleanupFileTreeRecovery> file_tree;
        std::shared_ptr<ControlCleanupFileSourceRecovery> file_sources;
    };
    std::shared_ptr<ControlCleanupJournal> journal;
    WallpaperApiProvider wallpaper_api;
    WallpaperDesktopProvider wallpaper_desktop;
    mutable std::mutex mutex;
    std::mutex admission_mutex;
    std::mutex finalization_mutex;
    std::condition_variable wake;
    bool stopping = false;
    std::vector<std::shared_ptr<ControlCleanupAdmission>> owners;
    std::vector<std::shared_ptr<ControlCleanupAdjudicationClaim>> adjudication_claims;
    std::vector<std::shared_ptr<ControlCleanupFileTreeRecovery>> file_tree_recoveries;
    std::vector<std::shared_ptr<ControlCleanupFileSourceRecovery>> file_source_recoveries;
    std::map<std::string, Finalization> finalizations;
    std::thread worker;
    mutable bool recovery_status_cached = false;
    mutable std::chrono::steady_clock::time_point recovery_status_at{};
    mutable ControlCleanupRecoveryStatus recovery_status_value;
    mutable std::mutex receipt_mutex;
    mutable bool receipt_cache_valid = false;
    mutable uint64_t receipt_cache_sequence = 0;
    mutable std::vector<ControlRoleReceiptSnapshot> receipt_cache;
    std::atomic<uint64_t> next_recovery_connection{UINT64_C(0x8000000000000000)};
};
ControlCleanupCoordinator::ControlCleanupCoordinator(std::shared_ptr<ControlCleanupJournal> journal,
    WallpaperApiProvider wallpaper_api, WallpaperDesktopProvider wallpaper_desktop)
    : impl_(std::make_unique<Impl>()) {
    impl_->journal = std::move(journal);
    impl_->wallpaper_api = std::move(wallpaper_api);
    impl_->wallpaper_desktop = std::move(wallpaper_desktop);
    impl_->worker = std::thread([this] {
        std::unique_lock lock(impl_->mutex);
        while (!impl_->stopping) {
            impl_->wake.wait_for(lock, std::chrono::seconds(1), [&] { return impl_->stopping; });
            if (impl_->stopping) break;
            lock.unlock();
            try { retry(); } catch (...) {} // allocation/backend failure leaves durable owners retained
            lock.lock();
        }
    });
}
ControlCleanupCoordinator::~ControlCleanupCoordinator() {
    { std::lock_guard lock(impl_->mutex); impl_->stopping = true; }
    impl_->wake.notify_all();
    if (impl_->worker.joinable()) impl_->worker.join();
    // Disk evidence remains intact when the producer exits with unresolved
    // resources. Destruction never fabricates a recovered/verified outcome.
}
QuicAdmissionResult ControlCleanupCoordinator::prepare(const ControlCleanupContext& context, bool input) {
    std::lock_guard admission_lock(impl_->admission_mutex);
    if (!impl_->journal) return {{}, failure("trusted cleanup journal is unavailable")};
    std::string error;
    if (impl_->journal->requires_reopen() && !impl_->journal->reconcile(&error)) return {{}, failure(error)};
    const auto sessions = impl_->journal->sessions();
    std::lock_guard lock(impl_->mutex);
    for (const auto& session : sessions) {
        if (session.verified()) continue;
        const auto found = std::find_if(impl_->owners.begin(), impl_->owners.end(), [&](const auto& owner) {
            return owner->context() == session.context;
        });
        if (found == impl_->owners.end()) return {{}, failure("an earlier cleanup owner requires trusted recovery")};
    }
    auto state = std::make_unique<ControlCleanupAdmission::Impl>();
    state->journal = impl_->journal; state->context = context;
    auto owner = std::shared_ptr<ControlCleanupAdmission>(new ControlCleanupAdmission(std::move(state)));
    impl_->owners.push_back(owner); // retain before the first disk write
    impl_->recovery_status_cached = false;
    Error prepared = Error::success();
    try { prepared = owner->prepare(input); }
    catch (...) { prepared = failure("durable admission allocation or preparation failed"); }
    return {std::move(owner), prepared};
}
void ControlCleanupCoordinator::retry() {
    std::vector<std::shared_ptr<ControlCleanupAdmission>> owners;
    { std::lock_guard lock(impl_->mutex); owners = impl_->owners; }
    for (const auto& owner : owners) { try { owner->retry(); } catch (...) {} }
    std::vector<std::shared_ptr<ControlCleanupFileTreeRecovery>> recoveries;
    { std::lock_guard lock(impl_->mutex); recoveries = impl_->file_tree_recoveries; }
    for (const auto& recovery : recoveries) {
        if (!recovery) continue;
        std::string error;
        try { recovery->reconcile(&error); } catch (...) {}
    }
    std::vector<std::shared_ptr<ControlCleanupFileSourceRecovery>> source_recoveries;
    { std::lock_guard lock(impl_->mutex); source_recoveries = impl_->file_source_recoveries; }
    for (const auto& recovery : source_recoveries) {
        if (!recovery) continue;
        std::string error;
        try { recovery->reconcile(&error); } catch (...) {}
    }
    // A participant's terminal proof is not the transaction's terminal proof.
    // Only attempt the atomic root/claim disposition after both coordinators
    // have independently completed against the same live claim.
    std::lock_guard finalization_lock(impl_->finalization_mutex);
    std::vector<std::pair<std::string, Impl::Finalization>> finalizations;
    {
        std::lock_guard lock(impl_->mutex);
        for (const auto& item : impl_->finalizations) finalizations.push_back(item);
    }
    std::vector<std::string> finalized;
    for (const auto& [session_id, state] : finalizations) {
        const auto security = state.security.lock();
        if (!state.claim || !security || !state.clock || !state.file_tree || !state.file_sources ||
            !state.file_tree->status().complete || !state.file_sources->status().complete) continue;
        std::string error;
        try {
            if (!state.claim->recover_wallpaper_baselines(*security, state.clock(),
                    impl_->wallpaper_api, impl_->wallpaper_desktop, &error)) continue;
            if (state.claim->finalize(*security, state.clock(), &error)) finalized.push_back(session_id);
        } catch (...) {
            // A failed finalization stays fenced and is retried on the next
            // coordinator tick; no participant completion is promoted.
        }
    }
    std::lock_guard lock(impl_->mutex);
    for (const auto& session_id : finalized) {
        impl_->finalizations.erase(session_id);
        std::erase_if(impl_->adjudication_claims, [&](const auto& claim) {
            return !claim || claim->owner().session_id == session_id;
        });
    }
    std::erase_if(impl_->owners, [](const auto& owner) { return owner->verified(); });
    std::erase_if(impl_->file_tree_recoveries, [](const auto& recovery) {
        return recovery && recovery->status().complete;
    });
    std::erase_if(impl_->file_source_recoveries, [](const auto& recovery) {
        return recovery && recovery->status().complete;
    });
    impl_->recovery_status_cached = false;
}
size_t ControlCleanupCoordinator::retained() const { std::lock_guard lock(impl_->mutex); return impl_->owners.size(); }
std::vector<ControlRoleReceiptSnapshot> ControlCleanupCoordinator::control_role_receipts(
    const std::string& reporting_runtime) const {
    const auto valid_id = [](const std::string& value) {
        return value.size() == 32 && std::all_of(value.begin(), value.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        });
    };
    if (!impl_->journal || !valid_id(reporting_runtime)) return {};
    std::lock_guard cache_lock(impl_->receipt_mutex);
    const auto current_sequence = impl_->journal->sequence();
    if (!impl_->receipt_cache_valid || impl_->receipt_cache_sequence != current_sequence) {
        std::string error;
        const auto history = impl_->journal->store_history(&error);
        if (!history) return {};
        using Key = std::tuple<std::string, std::string, uint64_t>;
        struct Group {
            ControlRoleReceiptSnapshot receipt;
            bool active = false;
            bool unresolved_cleanup = false;
        };
        std::map<Key, Group> groups;
        const std::string source_head = hex_bytes(history->head().data(), history->head().size());
        for (const auto& session : history->sessions()) {
            const auto& context = session.context;
            if (context.subject.empty() || context.policy_serial == 0 || !valid_id(context.runtime_id) ||
                std::none_of(context.revision.begin(), context.revision.end(), [](uint8_t byte) { return byte != 0; }) ||
                session.resources.empty()) continue;
            const std::string revision = revision_hex(context.revision);
            auto& group = groups[{context.subject, revision, context.policy_serial}];
            auto& receipt = group.receipt;
            receipt.subject = context.subject;
            receipt.revision = revision;
            receipt.policy_serial = context.policy_serial;
            receipt.sequence = history->sequence();
            receipt.source_head = source_head;
            // A recovery fence keeps the source transaction unresolved even
            // when its producer did not append End before crashing. Resource
            // verification alone must not promote this group to complete.
            if (!session.adjudication_session.empty()) {
                group.unresolved_cleanup = true;
            } else if (!session.ended) {
                group.active = true;
            } else if (!session.verified()) {
                group.unresolved_cleanup = true;
            }
            for (const auto& resource : session.resources) {
                ControlRoleReceiptResourceSnapshot item;
                item.session = context.session_id;
                item.revision = revision;
                item.policy_serial = context.policy_serial;
                item.id = resource.id;
                item.kind = static_cast<uint32_t>(resource.kind);
                item.state = resource.disposition == ControlCleanupDisposition::Verified && !resource.effect_pending
                    ? "verified" : "pending";
                item.evidence_digest = resource_evidence_digest(resource);
                receipt.resources.push_back(std::move(item));
            }
        }
        std::vector<ControlRoleReceiptSnapshot> receipts;
        receipts.reserve(groups.size());
        for (auto& [key, group] : groups) {
            (void)key;
            auto& receipt = group.receipt;
            const bool pending = std::any_of(receipt.resources.begin(), receipt.resources.end(),
                [](const auto& resource) { return resource.state == "pending"; });
            // Recovery under a newer policy can leave an older group with
            // verified resources but an unfinished transaction. The v1 wire
            // format requires a pending resource for cleanup_pending; retain
            // applied until finalization without fabricating resource state.
            receipt.state = group.unresolved_cleanup && pending ? "cleanup_pending" :
                group.active || group.unresolved_cleanup ? "applied" : "complete";
            std::sort(receipt.resources.begin(), receipt.resources.end(), [](const auto& left, const auto& right) {
                return left.session == right.session ? left.id < right.id : left.session < right.session;
            });
            receipts.push_back(std::move(receipt));
        }
        impl_->receipt_cache = std::move(receipts);
        impl_->receipt_cache_sequence = history->sequence();
        impl_->receipt_cache_valid = true;
    }
    auto receipts = impl_->receipt_cache;
    for (auto& receipt : receipts) receipt.runtime_id = reporting_runtime;
    return receipts;
}
ControlCleanupRecoveryStatus ControlCleanupCoordinator::recovery_status() const {
    ControlCleanupRecoveryStatus result;
    std::set<std::string> retained_sessions;
    {
        std::lock_guard lock(impl_->mutex);
        const auto now = std::chrono::steady_clock::now();
        if (impl_->recovery_status_cached && now - impl_->recovery_status_at < std::chrono::seconds(1))
            return impl_->recovery_status_value;
        result.retained_owners = impl_->owners.size();
        for (const auto& owner : impl_->owners) {
            if (owner) retained_sessions.insert(owner->context().session_id);
        }
    }
    if (!impl_->journal) {
        result.error = "trusted cleanup journal is unavailable";
        return result;
    }
    std::string error;
    const auto history = impl_->journal->store_history(&error);
    if (!history) {
        result.error = error.empty() ? "trusted cleanup journal history is unavailable" : error;
        return result;
    }
    result.journal_available = true;
    bool scan_ok = true;
    std::set<std::string> roots;
    size_t outstanding_sessions = 0;
    for (const auto& session : history->sessions()) {
        if (session.outstanding()) ++outstanding_sessions;
        if (session.recovery_root.empty()) roots.insert(session.context.session_id);
    }
    const auto remember_error = [&](const std::string& value) {
        if (result.error.empty()) result.error = value;
    };
    bool all_exited = true;
    bool observed_lineage = false;
    for (const auto& session : history->sessions()) {
        if (!session.outstanding() || !session.recovery_root.empty() ||
            retained_sessions.contains(session.context.session_id)) continue;
        observed_lineage = true;
        ++result.pending_lineages;
        result.pending_original_sessions.push_back(session.context.session_id);
        std::string lineage_error;
        const auto lineage = ControlCleanupRecoveryLineage::read(
            history, session.context.session_id, &lineage_error);
        if (!lineage) {
            scan_ok = false;
            remember_error(lineage_error.empty() ? "durable recovery lineage cannot be reconstructed" : lineage_error);
            continue;
        }
        result.pending_sessions += lineage->sessions().size();
        result.pending_resources += lineage->resource_count();
        result.pending_effects += lineage->pending_effects();
        result.abandoned_resources += lineage->abandoned_resources();
        result.has_unknown_effect = result.has_unknown_effect || lineage->pending_effects() != 0;
        std::string producer_error;
        const auto producers = ControlCleanupRecoveryProducerSet::observe(lineage, &producer_error);
        if (!producers) {
            result.producer_observation_complete = false;
            all_exited = false;
            remember_error(producer_error.empty() ? "one or more original producers have no confirmed exit evidence" : producer_error);
            continue;
        }
        for (const auto& exit : producers->exits()) {
            if (exit->outcome() == ControlCleanupProducerExit::Outcome::PidReused)
                result.has_pid_reuse = true;
        }
        // observe() only returns a producer set after every exact process in
        // this lineage has a confirmed termination observation.
    }
    // A participant with a non-empty root must be covered by the root scan.
    // Treat an orphaned fence as an incomplete scan instead of presenting a
    // partial status that could be mistaken for a recoverable transaction.
    for (const auto& session : history->sessions()) {
        if (session.outstanding() && !session.recovery_root.empty() &&
            !roots.contains(session.recovery_root)) {
            scan_ok = false;
            remember_error("durable recovery participant refers to a missing original root");
        }
    }
    if (!observed_lineage) all_exited = true;
    result.all_producers_exited = all_exited;
    result.scan_complete = scan_ok;
    result.recovery_ready = result.scan_complete && result.pending_lineages != 0 &&
        result.producer_observation_complete && result.all_producers_exited;
    {
        std::lock_guard lock(impl_->mutex);
        result.retained_owners = impl_->owners.size();
        impl_->recovery_status_value = result;
        impl_->recovery_status_at = std::chrono::steady_clock::now();
        impl_->recovery_status_cached = true;
    }
    return result;
}
std::shared_ptr<ControlCleanupAdjudicationClaim> ControlCleanupCoordinator::adjudicate(
    const std::string& original_session, const ClientHello& hello,
    const std::string& peer_address, const HostSecurity::TicketRequest& ticket,
    HostSecurity& security, int64_t now, std::string* error) {
    if (error) error->clear();
    std::lock_guard admission_lock(impl_->admission_mutex);
    if (!impl_->journal) {
        if (error) *error = "trusted cleanup journal is unavailable";
        return {};
    }
    std::string detail;
    const auto snapshot = impl_->journal->store_history(&detail);
    const auto lineage = snapshot ? ControlCleanupRecoveryLineage::read(snapshot, original_session, &detail) : nullptr;
    if (!lineage || !lineage->original().outstanding()) {
        if (error) *error = detail.empty() ? "the requested recovery lineage is unavailable or already settled" : detail;
        return {};
    }
    const auto producers = ControlCleanupRecoveryProducerSet::observe(lineage, &detail);
    if (!producers) {
        if (error) *error = detail.empty() ? "every recovery producer must have confirmed exit evidence" : detail;
        return {};
    }
    AccessTicket decoded;
    // TicketRequest retains the signed envelope, including its trailing
    // Ed25519 signature. Decode only the canonical envelope here; the full
    // signed bytes are still passed unchanged to HostSecurity below, where
    // issuer signature, possession proof, policy and replay are verified.
    const auto& signed_ticket = ticket.signed_ticket;
    if (signed_ticket.size() <= kTicketSignatureSize || signed_ticket.size() > kTicketMaxSigned) {
        if (error) *error = "recovery adjudication requires a signed v2 control-role ticket";
        return {};
    }
    const std::vector<uint8_t> envelope(signed_ticket.begin(), signed_ticket.end() - kTicketSignatureSize);
    if (decode_access_ticket(envelope, &decoded) != TicketError::None ||
        decoded.subject.empty() || std::none_of(decoded.control_role_revision.begin(), decoded.control_role_revision.end(), [](auto v) { return v != 0; })) {
        if (error) *error = "recovery adjudication requires a signed v2 control-role ticket";
        return {};
    }
    ControlCleanupContext owner;
    if (!capture_control_cleanup_process(owner, &detail)) {
        if (error) *error = detail.empty() ? "recovery worker identity is unavailable" : detail;
        return {};
    }
    owner.store = lineage->original().context.store;
    owner.runtime_id = generate_control_cleanup_id();
    owner.session_id = generate_control_cleanup_id();
    owner.connection_id = impl_->next_recovery_connection.fetch_add(1);
    owner.subject = decoded.subject;
    owner.revision = decoded.control_role_revision;
    uint32_t ceiling = 0; uint64_t serial = 0;
    if (!security.control_role_allows(owner.subject, owner.revision, &ceiling, &detail, &serial) || !serial) {
        if (error) *error = detail.empty() ? "the current managed control role does not authorize recovery" : detail;
        return {};
    }
    owner.policy_serial = serial;
    ControlCleanupAdjudicationRequest request;
    request.journal = impl_->journal;
    request.producers = producers;
    request.owner = owner;
    const auto grant = security.authorize_cleanup_adjudication(
        request, hello, peer_address, now, &ticket, &detail);
    if (!grant) {
        if (error) *error = detail.empty() ? "the current ticket or recovery authorization was refused" : detail;
        return {};
    }
    auto claim = impl_->journal->claim_adjudication(security, grant, now, &detail);
    if (!claim) {
        if (error) *error = detail.empty() ? "recovery adjudication claim was not published" : detail;
        return {};
    }
    {
        std::lock_guard lock(impl_->mutex);
        impl_->adjudication_claims.push_back(claim);
        impl_->recovery_status_cached = false;
    }
    return claim;
}
std::shared_ptr<ControlCleanupFileTreeRecovery> ControlCleanupCoordinator::recover_file_tree(
    const std::shared_ptr<ControlCleanupAdjudicationClaim>& claim,
    const std::shared_ptr<HostSecurity>& security, std::function<int64_t()> clock, std::string* error) {
    if (error) error->clear();
    if (!claim || !security || !clock) {
        if (error) *error = "ClipboardStaging recovery needs the worker claim, security instance and clock";
        return {};
    }
    auto finalization_clock = clock;
    auto recovery = ControlCleanupFileTreeRecovery::allocate(claim, security, std::move(clock), error);
    if (!recovery) return {};
    {
        std::lock_guard lock(impl_->mutex);
        auto& finalization = impl_->finalizations[claim->owner().session_id];
        if (finalization.claim && finalization.claim != claim) {
            if (error) *error = "a different adjudication claim already owns transaction finalization";
            return {};
        }
        finalization.claim = claim;
        finalization.security = security;
        // Keep the same authorization clock for every later retry/finalization.
        finalization.clock = std::move(finalization_clock);
        finalization.file_tree = recovery;
        impl_->file_tree_recoveries.push_back(recovery);
    }
    std::string reconcile_error;
    recovery->reconcile(&reconcile_error);
    // A pending participant is an expected durable outcome. Only allocation
    // failure is a request failure; the worker retry loop keeps this object.
    return recovery;
}
std::shared_ptr<ControlCleanupFileSourceRecovery> ControlCleanupCoordinator::recover_file_sources(
    const std::shared_ptr<ControlCleanupAdjudicationClaim>& claim,
    const std::shared_ptr<HostSecurity>& security, std::function<int64_t()> clock, std::string* error) {
    if (error) error->clear();
    if (!claim || !security || !clock) {
        if (error) *error = "CFO6 source recovery needs the worker claim, security instance and clock";
        return {};
    }
    auto finalization_clock = clock;
    auto recovery = ControlCleanupFileSourceRecovery::allocate(claim, security, std::move(clock), error);
    if (!recovery) return {};
    {
        std::lock_guard lock(impl_->mutex);
        auto& finalization = impl_->finalizations[claim->owner().session_id];
        if (finalization.claim && finalization.claim != claim) {
            if (error) *error = "a different adjudication claim already owns transaction finalization";
            return {};
        }
        finalization.claim = claim;
        finalization.security = security;
        finalization.clock = std::move(finalization_clock);
        finalization.file_sources = recovery;
        impl_->file_source_recoveries.push_back(recovery);
    }
    std::string reconcile_error;
    recovery->reconcile(&reconcile_error);
    return recovery;
}
} // namespace chast
