#define NOMINMAX
#include "chast/control_cleanup_file_adjudication.h"
#include "chast/host_security.h"
#include <windows.h>
#include <winternl.h>
#include <openssl/sha.h>
#include <algorithm>
#include <mutex>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
enum class Api : uint8_t { Pin = 1, Open, Query, Name, Delete, Close };
using OpenRelative = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
using StatusError = ULONG(WINAPI*)(NTSTATUS);
bool fail(std::string* e, const std::string& why) { if (e) *e = why; return false; }
void number(Bytes& b, uint64_t n, unsigned width = 8) { for (unsigned i = 0; i < width; ++i) b.push_back(static_cast<uint8_t>(n >> (8 * i))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 2); b.insert(b.end(), s.begin(), s.end()); }
void path(Bytes& b, const std::wstring& s) { number(b, s.size(), 2); for (auto c : s) number(b, static_cast<uint16_t>(c), 2); }
void hash(Bytes& b, const Bytes& v) { std::array<uint8_t, 32> h{}; SHA256(v.data(), v.size(), h.data()); b.insert(b.end(), h.begin(), h.end()); }
void identity(Bytes& b, const DirectoryIdentity& i) { number(b, i.volume); b.insert(b.end(), i.file_id.begin(), i.file_id.end()); number(b, i.created); number(b, i.attributes, 4); number(b, i.links, 4); }
std::wstring system_path(const std::filesystem::path& p) { auto s = p.wstring(); return s.starts_with(L"\\\\?\\") ? s : s.starts_with(L"\\\\") ? L"\\\\?\\UNC\\" + s.substr(2) : L"\\\\?\\" + s; }
uint64_t bits(HANDLE h) { return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h)); }
HANDLE handle(uint64_t h) { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(h)); }
bool plain(const DirectoryIdentity& i, bool directory) { return i.created && i.file_id != std::array<uint8_t, 16>{} && !(i.attributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
    (directory ? bool(i.attributes & FILE_ATTRIBUTE_DIRECTORY) : !(i.attributes & FILE_ATTRIBUTE_DIRECTORY) && i.links == 1); }
struct Returned {
    Api api{}; uint64_t handle = 0, information = 0; uint32_t io_status = 0;
    std::array<uint32_t, 2> values{}, errors{}; DirectoryIdentity id; std::wstring name;
};
Bytes returned(const Returned& r, const Bytes& intent) {
    Bytes b{'A','F','R','1',static_cast<uint8_t>(r.api)}; hash(b, intent); number(b, r.handle); number(b, r.information); number(b, r.io_status, 4);
    for (unsigned i = 0; i < 2; ++i) { number(b, r.values[i], 4); number(b, r.errors[i], 4); } identity(b, r.id); path(b, r.name); return b;
}
}
struct ControlCleanupFileAdjudication::Impl {
    std::shared_ptr<ControlCleanupAdjudicationClaim> claim;
    std::shared_ptr<HostSecurity> security;
    std::shared_ptr<const ControlCleanupFileHistory> history;
    std::function<int64_t()> clock;
    std::shared_ptr<ControlCleanupFileAdjudication> retained;
    mutable std::mutex mutex;
    uint64_t resource = 0, sequence = 0;
    Bytes preparation, intent, result, proof;
    bool prepared = false, retiring = false, pending = false, submitted = false, inspected = false, resolved = false, cleaned = false;
    bool durable_retiring = false, durable_pending = false;
    Bytes inherited_terminal;
    bool deleted = false;
    bool target_closed = false, probes_started = false;
    size_t probe_cursor = 0;
    std::string error;
    std::vector<std::filesystem::path> paths;
    struct Anchor { uint64_t handle = 0; bool queried = false; };
    std::vector<Anchor> anchors;
    struct Row { uint64_t handle = 0; bool opened = false, absent = false, queried = false, named = false; uint32_t open_error = 0; DirectoryIdentity id; std::wstring name; };
    std::vector<Row> rows;
    ControlCleanupFileNamespace state = ControlCleanupFileNamespace::Unknown;
    size_t matched = SIZE_MAX;
    FileObjectIdentity matched_identity;
    OpenRelative open = nullptr;
    StatusError status_error = nullptr;
    bool current(std::string* e) { return !retiring && claim->current(*security, clock(), e); }
    std::optional<ControlCleanupResource> record() const {
        for (const auto& s : claim->journal()->sessions()) if (s.context.session_id == claim->owner().session_id)
            for (const auto& r : s.resources) if (r.id == resource) return r;
        return {};
    }
    bool ensure_prepared(std::string* e) {
        if (claim->journal()->requires_reopen() && !claim->journal()->reconcile(e)) return false;
        const auto r = record();
        if (r) {
            if (r->prepared != preparation) return fail(e, "new file adjudicator preparation was replaced");
            prepared = true;
            if (r->disposition == ControlCleanupDisposition::Abandoned)
                return fail(e, "new file adjudicator was durably abandoned");
            sequence = r->effect_sequence;
            durable_retiring = r->disposition == ControlCleanupDisposition::Retiring;
            if (r->disposition == ControlCleanupDisposition::Verified) {
                proof = r->retirement_evidence;
                resolved = true; cleaned = true; inspected = true;
            }
            if (r->effect_pending) {
                // The old worker may have submitted a native call and died
                // before its return was recorded. This is unknown effect;
                // never turn it into NotSubmitted or repeat the call.
                pending = true; durable_pending = true; submitted = true;
                intent = r->effect_intent; result = r->effect_result;
            }
            return true;
        }
        if (retiring) return fail(e, "new file adjudicator never published its preparation");
        if (!current(e)) return false;
        prepared = claim->journal()->prepare_with_cleanup(claim->owner().session_id, resource, history->original().resource().kind,
            preparation, 16 + (rows.size() + anchors.size()) * 4, e);
        if (!prepared || inherited_terminal.empty()) return prepared;
        if (!claim->journal()->retire(claim->owner().session_id, resource, e) ||
            !claim->journal()->verify(claim->owner().session_id, resource, inherited_terminal, e)) return false;
        proof = inherited_terminal; resolved = true; inspected = true; cleaned = true;
        return true;
    }
    bool reconcile(std::string* e) {
        if (durable_pending) return fail(e, "new file adjudicator has an unknown native effect from a departed worker");
        if (!pending) return true;
        if (claim->journal()->requires_reopen() && !claim->journal()->reconcile(e)) return false;
        const auto r = record();
        if (!r || r->prepared != preparation) return fail(e, "new file adjudicator lost its original preparation");
        const auto& owner = claim->owner().session_id;
        if (submitted) {
            if (r->effect_sequence == sequence && !r->effect_pending && r->effect_result == result) { pending = false; return true; }
            if (!r->effect_pending || r->effect_sequence != sequence || r->effect_intent != intent) return fail(e, "new file actual result no longer matches its exact intent");
            if (!claim->journal()->effect_result(owner, resource, sequence, result, e)) return false;
            pending = false; return true;
        }
        // No native call happened. A durable no-submit may be written only by
        // this retained actual owner, after closing its ordinary admission.
        if (!retiring) return fail(e, "file adjudicator intent was not submitted; independently clean its retained owner");
        if (r->effect_sequence == sequence && !r->effect_pending && r->effect_not_submitted && r->effect_intent == intent) { pending = false; return true; }
        if (!claim->journal()->effect_not_submitted(owner, resource, sequence, intent, e)) return false;
        pending = false; return true;
    }
    Returned execute(Api api, uint64_t target, size_t slot) {
        Returned r; r.api = api; r.handle = target;
        if (api == Api::Pin) {
            HANDLE h = CreateFileW(system_path(paths[slot]).c_str(), FILE_READ_ATTRIBUTES | FILE_LIST_DIRECTORY,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            r.values[0] = h != INVALID_HANDLE_VALUE; r.errors[0] = r.values[0] ? 0 : GetLastError(); r.handle = r.values[0] ? bits(h) : 0;
        } else if (api == Api::Open) {
            auto leaf = history->names()[slot]; UNICODE_STRING name{}; name.Buffer = leaf.data(); name.Length = static_cast<USHORT>(leaf.size() * 2); name.MaximumLength = name.Length;
            OBJECT_ATTRIBUTES attr{}; attr.Length = sizeof(attr); attr.RootDirectory = handle(anchors.back().handle); attr.ObjectName = &name; attr.Attributes = OBJ_CASE_INSENSITIVE;
            HANDLE h = nullptr; IO_STATUS_BLOCK io{};
            const ACCESS_MASK access = FILE_READ_ATTRIBUTES | SYNCHRONIZE | (temporary_file_object(history->preparation().mode) ? DELETE : 0);
            const auto status = open(&h, access, &attr, &io, nullptr, FILE_ATTRIBUTE_NORMAL, 0, FILE_OPEN,
                FILE_SYNCHRONOUS_IO_NONALERT | (history->directory() ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE) | FILE_OPEN_REPARSE_POINT, nullptr, 0);
            r.values[0] = static_cast<uint32_t>(status); r.errors[0] = status >= 0 ? 0 : status_error(status); r.handle = h ? bits(h) : 0;
            r.io_status = static_cast<uint32_t>(io.Status); r.information = io.Information;
        } else if (api == Api::Query) {
            FILE_ID_INFO id{}; BY_HANDLE_FILE_INFORMATION info{};
            r.values[0] = GetFileInformationByHandleEx(handle(target), FileIdInfo, &id, sizeof(id)); r.errors[0] = r.values[0] ? 0 : GetLastError();
            r.values[1] = GetFileInformationByHandle(handle(target), &info); r.errors[1] = r.values[1] ? 0 : GetLastError();
            if (r.values[0]) { r.id.volume = id.VolumeSerialNumber; std::copy(std::begin(id.FileId.Identifier), std::end(id.FileId.Identifier), r.id.file_id.begin()); }
            if (r.values[1]) { r.id.created = (uint64_t(info.ftCreationTime.dwHighDateTime) << 32) | info.ftCreationTime.dwLowDateTime; r.id.attributes = info.dwFileAttributes; r.id.links = info.nNumberOfLinks; }
        } else if (api == Api::Name) {
            std::vector<wchar_t> name(kFileObjectNameCapacity);
            r.values[0] = GetFinalPathNameByHandleW(handle(target), name.data(), static_cast<DWORD>(name.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
            r.errors[0] = r.values[0] ? 0 : GetLastError(); if (r.values[0] && r.values[0] < name.size()) r.name.assign(name.data(), r.values[0]);
        } else if (api == Api::Delete) {
            FILE_DISPOSITION_INFO disposition{TRUE}; r.values[0] = SetFileInformationByHandle(handle(target), FileDispositionInfo, &disposition, sizeof(disposition)); r.errors[0] = r.values[0] ? 0 : GetLastError();
        } else if (api == Api::Close) { r.values[0] = CloseHandle(handle(target)); r.errors[0] = r.values[0] ? 0 : GetLastError(); }
        return r;
    }
    void observed(const Returned& r, size_t slot, bool parent) {
        if (r.api == Api::Pin && r.handle) anchors[slot].handle = r.handle;
        if (r.api == Api::Open) {
            auto& row = rows[slot]; row.handle = r.handle; row.open_error = r.errors[0];
            row.opened = static_cast<int32_t>(r.values[0]) >= 0 && r.values[0] != 0x103 && static_cast<int32_t>(r.io_status) >= 0 && r.information == FILE_OPENED && row.handle;
            row.absent = !row.handle && (row.open_error == ERROR_FILE_NOT_FOUND || row.open_error == ERROR_PATH_NOT_FOUND);
        }
        if (r.api == Api::Query) {
            if (parent) anchors[slot].queried = r.values[0] && r.values[1] && plain(r.id, true) && r.id.same_object(history->parent_chain()[slot]);
            else { rows[slot].id = r.id; rows[slot].queried = r.values[0] && r.values[1]; }
        }
        if (r.api == Api::Name) { rows[slot].name = r.name; rows[slot].named = !r.name.empty() &&
            file_object_name_disposition(history->preparation(), history->names()[slot], r.name) != FileObjectNameDisposition::Unknown; }
        if (r.api == Api::Delete && r.values[0]) deleted = true;
        if (r.api == Api::Close && r.values[0]) { if (parent) anchors[slot].handle = 0; else rows[slot].handle = 0; }
    }
    bool call(Api api, uint64_t target, size_t slot, bool parent, bool cleanup, std::string* e) {
        if (pending) return fail(e, "actual file call is awaiting its original journal confirmation");
        if (!cleanup && !current(e)) return false;
        intent = {'A','F','I','1',static_cast<uint8_t>(api)}; number(intent, ++sequence); number(intent, target); number(intent, slot); number(intent, parent, 1);
        hash(intent, preparation); if (api == Api::Pin) path(intent, paths[slot].wstring()); if (api == Api::Open) path(intent, history->names()[slot]);
        result.clear(); pending = true; submitted = false;
        const auto& owner = claim->owner().session_id;
        if (!(cleanup ? claim->journal()->cleanup_intent(owner, resource, sequence, intent, e) : claim->journal()->effect_intent(owner, resource, sequence, intent, e))) return false;
        if (!cleanup && !current(e)) return false;
        submitted = true; const auto actual = execute(api, target, slot); observed(actual, slot, parent); result = returned(actual, intent);
        if (!claim->journal()->effect_result(owner, resource, sequence, result, e)) return false;
        pending = false; return true;
    }
    bool inspect(std::string* e) {
        if (retiring) return fail(e, "actual file adjudicator ordinary admission is closed");
        if (!ensure_prepared(e) || !reconcile(e) || !current(e)) return false;
        if (inspected) return true;
        for (size_t i = 0; i < anchors.size(); ++i) {
            auto& a = anchors[i];
            if (!a.handle && !call(Api::Pin, 0, i, true, false, e)) return false;
            if (!a.handle) return fail(e, "cannot pin the original parent identity chain");
            if (!a.queried && !call(Api::Query, a.handle, i, true, false, e)) return false;
            if (!a.queried) return fail(e, "original parent is replaced, unverified or a reparse point");
        }
        size_t owned = 0, foreign = 0, ambiguous = 0;
        for (size_t i = 0; i < rows.size(); ++i) {
            auto& r = rows[i];
            if (!r.opened && r.handle) return fail(e, "relative file open returned an ambiguous native handle; close this owner independently");
            if (!r.absent && !r.opened) { if (!call(Api::Open, 0, i, false, false, e)) return false; }
            if (r.absent) continue;
            if (!r.opened) return fail(e, "recorded file name cannot be opened exclusively (Windows error " + std::to_string(r.open_error) + ")");
            if (!r.queried && !call(Api::Query, r.handle, i, false, false, e)) return false;
            if (!r.queried) return fail(e, "actual recorded file identity cannot be queried");
            if (!r.named && !call(Api::Name, r.handle, i, false, false, e)) return false;
            if (!r.named) return fail(e, "actual recorded file name escaped its pinned original parent");
            if (!history->identity_known() || (r.id.same_object(history->identity()) && !plain(r.id, history->directory()))) ++ambiguous;
            else if (r.id.same_object(history->identity())) { ++owned; matched = i; matched_identity = r.id; }
            else ++foreign;
        }
        inspected = true;
        state = ambiguous || owned > 1 || (owned && foreign) ? ControlCleanupFileNamespace::Ambiguous : owned ?
            (matched == 0 ? ControlCleanupFileNamespace::Temporary : ControlCleanupFileNamespace::Published) : foreign ? ControlCleanupFileNamespace::Replaced : ControlCleanupFileNamespace::Absent;
        return true;
    }
    bool finish(std::string* e) {
        if (claim->journal()->requires_reopen() && !claim->journal()->reconcile(e)) return false;
        const auto r = record();
        if (!r) { if (std::any_of(rows.begin(), rows.end(), [](const auto& row) { return row.handle; }) ||
            std::any_of(anchors.begin(), anchors.end(), [](const auto& a) { return a.handle; })) return fail(e, "actual file owner lost its durable preparation"); cleaned = true; return true; }
        if (r->prepared != preparation) return fail(e, "file cleanup cannot retire another owner");
        if (r->disposition == ControlCleanupDisposition::Verified) {
            if (proof.empty() || r->retirement_evidence != proof || std::any_of(rows.begin(), rows.end(), [](const auto& row) { return row.handle; }) ||
                std::any_of(anchors.begin(), anchors.end(), [](const auto& a) { return a.handle; })) return fail(e, "file owner terminal evidence changed");
            cleaned = true; return true;
        }
        if (r->disposition == ControlCleanupDisposition::Open && !claim->journal()->retire(claim->owner().session_id, resource, e)) return false;
        if (!reconcile(e)) return false;
        for (size_t i = 0; i < rows.size(); ++i) if (rows[i].handle) {
            if (!call(Api::Close, rows[i].handle, i, false, true, e)) return false;
            if (rows[i].handle) return fail(e, "actual adjudication file Close failed");
        }
        for (size_t i = anchors.size(); i; --i) if (anchors[i-1].handle) {
            if (!call(Api::Close, anchors[i-1].handle, i-1, true, true, e)) return false;
            if (anchors[i-1].handle) return fail(e, "actual adjudication parent Close failed");
        }
        proof = {'A','F','E','1'}; hash(proof, preparation); number(proof, sequence); number(proof, static_cast<uint8_t>(state), 1);
        number(proof, inspected, 1); number(proof, resolved, 1); number(proof, deleted, 1); hash(proof, history->evidence());
        if (!claim->journal()->verify(claim->owner().session_id, resource, proof, e)) {
            if (!claim->journal()->requires_reopen() || !claim->journal()->reconcile(e)) return false;
            const auto done = record(); if (!done || done->disposition != ControlCleanupDisposition::Verified || done->retirement_evidence != proof) return false;
        }
        cleaned = true; return true;
    }
};
ControlCleanupFileAdjudication::ControlCleanupFileAdjudication(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
ControlCleanupFileAdjudication::~ControlCleanupFileAdjudication() = default;
std::shared_ptr<ControlCleanupFileAdjudication> ControlCleanupFileAdjudication::allocate(std::shared_ptr<ControlCleanupAdjudicationClaim> claim,
    std::shared_ptr<HostSecurity> security, std::shared_ptr<const ControlCleanupFileHistory> history, std::function<int64_t()> clock,
    std::string* error, uint64_t durable_resource, std::vector<uint8_t> inherited_terminal) {
    if (error) error->clear();
    if (!claim || !security || !history || !clock || history->lineage().get() != &claim->lineage() || !claim->current(*security, clock(), error)) return {};
    auto p = std::make_unique<Impl>(); p->claim = claim; p->security = std::move(security); p->history = std::move(history); p->clock = std::move(clock);
    p->inherited_terminal = std::move(inherited_terminal);
    // Build only the in-memory operation plan before publishing preparation.
    // The native parent handles are still opened later, after a predecessor
    // terminal proof has had a chance to short-circuit successor recovery.
    for (auto path = std::filesystem::path(p->history->preparation().parent).lexically_normal(); !path.empty(); path = path.parent_path()) {
        p->paths.push_back(path); if (path == path.root_path()) break;
    }
    std::reverse(p->paths.begin(), p->paths.end());
    if (p->paths.size() != p->history->parent_chain().size() || p->paths.empty()) {
        fail(error, "original path does not have the complete saved parent identity chain");
        return {};
    }
    p->anchors.resize(p->paths.size()); p->rows.resize(p->history->names().size());
    { std::lock_guard lock(claim->resources_mutex_);
      const auto key = std::make_pair(p->history->original().context().session_id, p->history->original().resource_id());
      if (!claim->files_.insert(key).second) { fail(error, "this source file already has a retained actual adjudication owner"); return {}; }
      p->resource = durable_resource ? durable_resource : claim->next_resource_++; }
    if (durable_resource && durable_resource <= ControlCleanupAdjudicationClaim::resource_id) {
        fail(error, "durable file participant resource id is reserved");
        std::lock_guard lock(claim->resources_mutex_);
        claim->files_.erase({p->history->original().context().session_id, p->history->original().resource_id()});
        return {};
    }
    // Derive the preparation from the immutable source resource. It must not
    // depend on the current claim's owner/proof, because a successor claim
    // rebuilds this participant after the worker process has crashed.
    p->preparation = {'C','F','X','2'}; number(p->preparation, p->resource);
    text(p->preparation, p->history->original().context().session_id);
    number(p->preparation, p->history->original().resource_id());
    number(p->preparation, p->history->directory(), 1);
    hash(p->preparation, p->history->original().resource().prepared);
    // Commit the complete source record sequence through a bounded digest;
    // never place an unbounded history copy into one CCJ payload frame.
    Bytes source_digest;
    number(source_digest, p->history->original().records().size());
    for (const auto& record : p->history->original().records()) {
        number(source_digest, record.sequence); number(source_digest, record.effect_sequence);
        number(source_digest, static_cast<uint8_t>(record.kind), 1); hash(source_digest, record.data);
    }
    hash(p->preparation, source_digest);
    // Recheck predecessor terminal evidence after deriving the exact
    // preparation. This keeps successor reconstruction independent of the
    // coordinator's discovery order and prevents a completed predecessor
    // from being mistaken for a fresh native operation.
    if (p->inherited_terminal.empty()) for (const auto* prior : claim->lineage().sessions()) {
        if (prior->context.session_id == claim->owner().session_id) continue;
        for (const auto& value : prior->resources)
            if (value.id == p->resource && value.prepared == p->preparation &&
                value.disposition == ControlCleanupDisposition::Verified && !value.retirement_evidence.empty())
                p->inherited_terminal = value.retirement_evidence;
    }
    auto owner = std::shared_ptr<ControlCleanupFileAdjudication>(new ControlCleanupFileAdjudication(std::move(p)));
    owner->impl_->retained = owner;
    // Keep the owner alive when durable preparation fails. The caller may
    // still need cleanup() to publish the exact NotSubmitted/close evidence
    // for a checkpoint failure, as the original owner did.
    if (!owner->impl_->ensure_prepared(error)) return owner;
    // A successor may be rebuilding a participant whose predecessor already
    // published its terminal proof. In that case the original namespace may
    // have been deleted or replaced by the predecessor; no new parent handle
    // or native API capability is needed to reuse the durable terminal state.
    if (owner->impl_->resolved || owner->impl_->durable_pending) {
        owner->impl_->retained.reset();
        return owner;
    }
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    owner->impl_->open = reinterpret_cast<OpenRelative>(GetProcAddress(ntdll, "NtCreateFile"));
    owner->impl_->status_error = reinterpret_cast<StatusError>(GetProcAddress(ntdll, "RtlNtStatusToDosError"));
    if (!owner->impl_->open || !owner->impl_->status_error) { fail(error, "actual relative file recovery APIs are unavailable"); return {}; }
    return owner;
}
bool ControlCleanupFileAdjudication::inspect(std::string* e) { std::lock_guard lock(impl_->mutex); if (e) e->clear(); const bool ok = impl_->inspect(e); impl_->error = ok || !e ? "" : *e; return ok; }
bool ControlCleanupFileAdjudication::dispose(std::string* e) {
    std::lock_guard lock(impl_->mutex); auto& p = *impl_;
    if (e) e->clear();
    const bool ok = [&] {
    if (p.cleaned || p.retiring) return fail(e, "actual file adjudicator ordinary admission is closed");
    if (p.history->directory()) {
        std::lock_guard resources(p.claim->resources_mutex_);
        for (const auto& child : p.history->children()) {
            const auto original = p.history->lineage()->source()->resource_history(p.history->original().context().session_id, child.resource, nullptr);
            bool durable_resolved = false;
            if (original) {
                const uint8_t role = original->resource().prepared.size() >= 3 &&
                    std::equal(original->resource().prepared.begin(), original->resource().prepared.begin() + 3, "CDA") ? 2 : 1;
                const auto participant = ControlCleanupAdjudicationClaim::participant_resource_id(
                    original->context().session_id, child.resource, role);
                for (const auto& session : p.claim->journal()->sessions()) if (session.context == p.claim->owner())
                    for (const auto& value : session.resources) if (value.id == participant &&
                        value.disposition == ControlCleanupDisposition::Verified && !value.retirement_evidence.empty())
                        durable_resolved = true;
            }
            if (!original || (original->resource().disposition != ControlCleanupDisposition::Verified &&
                !p.claim->resolved_resources_.contains({original->context().session_id, child.resource}) && !durable_resolved))
                return fail(e, "original directory child has not completed its independent actual disposition and cleanup");
        }
    }
    if (!p.inspect(e)) return false;
    if (p.resolved) return true;
    if (p.state == ControlCleanupFileNamespace::Absent) { p.resolved = true; return true; }
    if (p.state == ControlCleanupFileNamespace::Replaced || p.state == ControlCleanupFileNamespace::Ambiguous)
        return fail(e, "original file namespace needs independent adjudication; preserve replaced/ambiguous objects");
    const bool keep = !temporary_file_object(p.history->preparation().mode) ||
        (p.history->preparation().mode == FileObjectMode::Temporary && p.state == ControlCleanupFileNamespace::Published);
    if (keep) { p.resolved = true; return true; }
    const auto i = p.matched;
    if (!p.deleted && !p.call(Api::Delete, p.rows[i].handle, i, false, false, e)) return false;
    if (!p.deleted) return fail(e, "actual original temporary file disposition failed");
    if (!p.target_closed) {
        if (p.rows[i].handle) {
            if (!p.call(Api::Close, p.rows[i].handle, i, false, false, e)) return false;
            if (p.rows[i].handle) return fail(e, "actual deleted file Close failed");
        }
        p.target_closed = true;
    }
    // Only after our acknowledged Delete/Close may a replacement at the old
    // name count as original namespace retirement; it is never deleted.
    if (!p.probes_started) {
        if (std::any_of(p.rows.begin(), p.rows.end(), [](const auto& row) { return row.handle; })) return fail(e, "another recorded file remains pinned during original deletion");
        for (auto& row : p.rows) row = {};
        p.probes_started = true;
    }
    for (; p.probe_cursor < p.rows.size(); ++p.probe_cursor) {
        const auto n = p.probe_cursor;
        if (!p.rows[n].opened && p.rows[n].handle) return fail(e, "post-disposition open returned an ambiguous handle; close this owner independently");
        if (!p.rows[n].opened && !p.rows[n].absent && !p.call(Api::Open, 0, n, false, false, e)) return false;
        if (p.rows[n].absent) continue;
        if (!p.rows[n].opened || (!p.rows[n].queried && !p.call(Api::Query, p.rows[n].handle, n, false, false, e)) || !p.rows[n].queried || p.rows[n].id.same_object(p.history->identity()))
            return fail(e, "original file namespace remains present or cannot be independently resolved");
        if (p.rows[n].handle) {
            if (!p.call(Api::Close, p.rows[n].handle, n, false, false, e)) return false;
            if (p.rows[n].handle) return fail(e, "actual post-disposition probe Close failed");
        }
    }
    p.resolved = true; return true;
    }();
    p.error = ok || !e ? "" : *e; return ok;
}
bool ControlCleanupFileAdjudication::cleanup(std::string* e) {
    auto self = shared_from_this(); std::unique_lock lock(impl_->mutex, std::try_to_lock); if (!lock.owns_lock()) return fail(e, "actual file adjudication call has not exited");
    if (e) e->clear();
    if (impl_->cleaned) return true; impl_->retiring = true;
    const bool done = impl_->finish(e); impl_->error = done || !e ? "" : *e;
    if (done) {
        if (impl_->resolved) {
            const uint8_t role = impl_->history->directory() ? 2 : 1;
            const auto& source = impl_->history->original();
            const bool stable_participant = impl_->resource == ControlCleanupAdjudicationClaim::participant_resource_id(
                source.context().session_id, source.resource_id(), role);
            if (stable_participant) (void)impl_->claim->record_resolved_resource(source.context().session_id,
                source.resource_id(), impl_->resource, source.context().session_id, source.resource_id(), role, nullptr);
            ControlCleanupAdjudicationClaim::ResolvedResource resolved;
            resolved.participant_session = impl_->claim->owner().session_id; resolved.participant_resource = impl_->resource;
            resolved.binding_session = source.context().session_id; resolved.binding_resource = source.resource_id();
            resolved.role = role; resolved.proof = impl_->proof;
            std::lock_guard resources(impl_->claim->resources_mutex_);
            impl_->claim->resolved_resources_.emplace(
                std::make_pair(source.context().session_id, source.resource_id()), std::move(resolved));
        }
        { std::lock_guard resources(impl_->claim->resources_mutex_);
          const auto original = std::make_pair(impl_->history->original().context().session_id, impl_->history->original().resource_id());
          impl_->claim->files_.erase(original); }
        impl_->retained.reset();
    }
    return done;
}
ControlCleanupFileAdjudicationStatus ControlCleanupFileAdjudication::status() const {
    std::unique_lock lock(impl_->mutex, std::try_to_lock); ControlCleanupFileAdjudicationStatus s;
    if (!lock.owns_lock()) { s.calling = true; return s; }
    const auto& p = *impl_; s.state = p.state; s.inspected = p.inspected && !p.pending; s.resolved = p.resolved && !p.pending; s.pending = p.pending; s.cleaned = p.cleaned; s.delete_accepted = p.deleted; s.error = p.error;
    if (p.matched < p.rows.size()) { s.matched_name = p.history->names()[p.matched]; s.observed = p.matched_identity; } return s;
}
uint64_t ControlCleanupFileAdjudication::resource_id() const { return impl_->resource; }
const Bytes& ControlCleanupFileAdjudication::evidence() const { return impl_->proof; }
}
