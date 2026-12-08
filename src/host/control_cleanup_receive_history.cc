#include "chast/control_cleanup_receive_history.h"
#include "chast/control_cleanup_receive_resume_history.h"
#include "chast/control_cleanup_barrier.h"
#include "chast/access_ticket.h"
#include "chast/protocol.h"
#include "chast/identity.h"
#include "chast/control_cleanup_receive.h"
#include "chast/control_cleanup_file.h"
#include "chast/control_cleanup_directory.h"
#include "chast/control_cleanup_file_history.h"
#include "chast/control_cleanup_source.h"
#include "chast/control_cleanup_file_access.h"
#include "chast/control_cleanup_file_access_scope.h"
#include <openssl/sha.h>
#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <cwchar>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
using Digest = std::array<uint8_t, 32>;
using Kind = ControlCleanupRecordKind;
bool fail(std::string* error, const char* message) { if (error) *error = message; return false; }
Digest digest(const Bytes& bytes) { Digest out{}; SHA256(bytes.data(), bytes.size(), out.data()); return out; }
void number(Bytes& b, uint64_t v, unsigned width = 8) { for (unsigned n = 0; n < width; ++n) b.push_back(static_cast<uint8_t>(v >> (8 * n))); }
void text(Bytes& b, const std::string& s) { number(b, s.size(), 2); b.insert(b.end(), s.begin(), s.end()); }
void hash(Bytes& b, const Bytes& value) { const auto h = digest(value); b.insert(b.end(), h.begin(), h.end()); }
void identity(Bytes& b, const DirectoryIdentity& i) {
    number(b, i.volume); b.insert(b.end(), i.file_id.begin(), i.file_id.end()); number(b, i.created); number(b, i.attributes, 4); number(b, i.links, 4);
}
bool tagged(const Bytes& b, const char* tag) { return b.size() >= 4 && std::equal(b.begin(), b.begin() + 4, tag); }
bool nonce(const std::string& value) {
    return value.size() == 32 && std::all_of(value.begin(), value.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
// Every length is bounded before allocation. Re-encoding below checks all
// canonical UTF-16, identifiers, reserved fields and version conditions.
struct Reader {
    const Bytes& bytes;
    size_t at = 0;
    bool good = true;
    uint64_t num(unsigned width = 8) {
        if (!good || width > bytes.size() - at) { good = false; return 0; }
        uint64_t value = 0; for (unsigned n = 0; n < width; ++n) value |= uint64_t(bytes[at++]) << (8 * n); return value;
    }
    Bytes take(size_t count) {
        if (!good || count > bytes.size() - at) { good = false; return {}; }
        Bytes out(bytes.begin() + at, bytes.begin() + at + count); at += count; return out;
    }
    Bytes blob(unsigned width = 2) { const auto count = num(width); return take(static_cast<size_t>(count)); }
    std::string str() { const auto b = blob(); return {b.begin(), b.end()}; }
    std::wstring path() {
        const auto count = num(2); if (!good || count > (bytes.size() - at) / 2) { good = false; return {}; }
        std::wstring out; out.reserve(static_cast<size_t>(count)); for (size_t n = 0; n < count; ++n) out.push_back(static_cast<wchar_t>(num(2))); return out;
    }
    template<size_t N> std::array<uint8_t, N> array() {
        std::array<uint8_t, N> out{}; const auto b = take(N); if (good) std::copy(b.begin(), b.end(), out.begin()); return out;
    }
    DirectoryIdentity id() {
        DirectoryIdentity i; i.volume = num(); i.file_id = array<16>(); i.created = num(); i.attributes = static_cast<uint32_t>(num(4)); i.links = static_cast<uint32_t>(num(4)); return i;
    }
    DirectoryProcess process() {
        DirectoryProcess p; p.pid = static_cast<uint32_t>(num(4)); p.session = static_cast<uint32_t>(num(4)); p.created = num(); p.sid = str(); return p;
    }
    bool done() const { return good && at == bytes.size(); }
};
bool binding(const Bytes& b, FileReceiveBinding& p) {
    if (!tagged(b, "CRB2")) return false;
    Reader r{b, 4}; p.resource = r.num(); p.object = r.str(); p.file_resource = r.num(); p.file_object = r.str();
    p.offer.transfer_id = static_cast<uint32_t>(r.num(4)); p.offer.generation = r.str(); p.offer.size = r.num(); p.offer.digest = r.array<32>();
    p.offer.final_leaf = r.path(); p.barrier.resource = r.num(); p.barrier.object = r.str(); p.sidecar_required = r.num(1) == 1;
    Bytes out; return r.done() && encode_file_receive_binding(p, out, nullptr) && out == b;
}
bool metadata(const Bytes& b, FileReceiveSidecarBinding& p) {
    if (!tagged(b, "CRM1")) return false;
    Reader r{b, 4}; if (!binding(r.blob(), p.receive)) return false;
    p.payload_identity = r.id(); p.payload_parent = r.path(); p.payload_preparation = r.array<32>();
    Bytes out; return r.done() && encode_file_receive_sidecar(p, out, nullptr) && out == b;
}
bool decode_checkpoint(const Bytes& b, FileReceiveCheckpoint& p) {
    if (!tagged(b, "CRK1")) return false;
    Reader r{b, 4}; if (!binding(r.blob(), p.binding)) return false;
    p.ordinal = r.num(); p.offset = r.num(); p.flush_sequence = r.num(); p.prefix_digest = r.array<32>();
    Bytes out; return r.done() && encode_file_receive_checkpoint(p, out, nullptr) && out == b;
}
bool borrow(const Bytes& b, DirectoryBorrowBinding& p) {
    if (!tagged(b, "CLN1")) return false;
    Reader r{b, 4}; p.resource = r.num(); p.object = r.str(); p.parent_resource = r.num(); p.parent_object = r.str();
    p.child.resource = r.num(); p.child.object = r.str(); p.child.kind = static_cast<DirectoryChildKind>(r.num(1));
    p.process = r.process(); p.root.handle = r.num(); p.root.identity = r.id(); p.path = r.path();
    Bytes out; return r.done() && encode_directory_borrow_binding(p, out, nullptr) && out == b;
}
FileAccessIdentity access_identity(Reader& r) {
    FileAccessIdentity p; p.token = r.num(); p.authentication = r.num(); p.modified = r.num(); p.expires = static_cast<int64_t>(r.num());
    p.type = static_cast<uint32_t>(r.num(4)); p.impersonation = static_cast<uint32_t>(r.num(4));
    p.groups = static_cast<uint32_t>(r.num(4)); p.privileges = static_cast<uint32_t>(r.num(4)); p.session = static_cast<uint32_t>(r.num(4)); p.sid = r.str(); return p;
}
bool access_borrow(const Bytes& b, FileAccessBorrowBinding& p) {
    if (!tagged(b, "CAB1")) return false;
    Reader r{b, 4}; p.object = r.str(); p.owner = r.str(); p.call.resource = r.num(); p.call.object = r.str(); p.handle = r.num(); p.identity = access_identity(r);
    Bytes canonical; return r.done() && encode_file_access_borrow(p, canonical, nullptr) && canonical == b;
}
bool access_scope(const Bytes& b, FileAccessScopePreparation& p) {
    if (!tagged(b, "CXS1")) return false;
    Reader r{b, 4}; p.binding.resource = r.num(); p.binding.object = r.str(); p.binding.restore_resource = r.num(); p.binding.restore_object = r.str();
    p.binding.mode = static_cast<FileAccessScopeMode>(r.num(1)); if (!access_borrow(r.blob(), p.binding.borrow)) return false;
    p.thread.process = r.process(); p.thread.id = static_cast<uint32_t>(r.num(4)); p.thread.created = r.num();
    Bytes canonical; return r.done() && encode_file_access_scope_preparation(p, canonical, nullptr) && canonical == b;
}
bool source_binding(const Bytes& b, FileSourceBinding& p) {
    if (!tagged(b, "CSB1")) return false;
    Reader r{b, 4}; p.resource = r.num(); p.object = r.str(); p.file_resource = r.num(); p.file_object = r.str();
    p.request.transfer_id = static_cast<uint32_t>(r.num(4)); p.request.generation = r.str(); p.request.final_leaf = r.path();
    if (!access_scope(r.blob(), p.access)) return false;
    p.barrier.resource = r.num(); p.barrier.object = r.str();
    Bytes canonical; return r.done() && encode_file_source_binding(p, canonical, nullptr) && canonical == b;
}
bool file_preparation(const Bytes& b, ControlCleanupResourceKind kind, FileObjectPreparation& p) {
    if (tagged(b, "CFO6")) {
        Reader r{b, 4}; const auto original = r.blob(4); FileSourceBinding source;
        if (!source_binding(r.blob(), source) || !r.done() || tagged(original, "CFO6") || !file_preparation(original, kind, p)) return false;
        p.source_binding = std::move(source);
        Bytes canonical; return encode_control_cleanup_file_preparation(p, kind, canonical, nullptr) && canonical == b;
    }
    if (b.size() < 4 || !std::equal(b.begin(), b.begin() + 3, "CFO") || b[3] < '1' || b[3] > '5') return false;
    Reader r{b, 4}; if (r.num() != 16 + static_cast<uint8_t>(kind)) return false;
    p.object_id = r.str(); bool has_borrow = b[3] == '2'; const bool has_barrier = b[3] >= '3';
    if (has_barrier) { const auto flag = r.num(1); if (flag > 1) return false; has_borrow = flag == 1; }
    if (has_borrow) { DirectoryBorrowBinding parent; if (!borrow(r.blob(), parent)) return false; p.borrowed_parent = std::move(parent); }
    if (has_barrier) { CleanupBarrierRef barrier; barrier.resource = r.num(); barrier.object = r.str(); p.cleanup_barrier = std::move(barrier); }
    p.mode = static_cast<FileObjectMode>(r.num(1)); p.process = r.process(); p.parent = r.path(); p.leaf = r.path();
    const auto count = r.num(1); if (count > 64) return false;
    for (size_t n = 0; n < count; ++n) { DirectoryAnchor a; a.handle = r.num(); a.identity = r.id(); p.anchors.push_back(a); }
    if (b[3] == '4') { FileReceiveBinding receive; if (!binding(r.blob(), receive)) return false; p.receive_binding = std::move(receive); }
    if (b[3] == '5') { FileReceiveSidecarBinding sidecar; if (!metadata(r.blob(), sidecar)) return false; p.sidecar_binding = std::move(sidecar); }
    Bytes out; return r.done() && encode_control_cleanup_file_preparation(p, kind, out, nullptr) && out == b;
}
bool preparation(const Bytes& b, FileObjectPreparation& p) {
    return (tagged(b, "CFO4") || tagged(b, "CFO5")) && file_preparation(b, ControlCleanupResourceKind::ClipboardStaging, p);
}
bool directory_preparation(const Bytes& b, DirectoryPreparation& p, ControlCleanupResourceKind kind = ControlCleanupResourceKind::ClipboardStaging) {
    if (!tagged(b, "CDA1") && !tagged(b, "CDA2") && !tagged(b, "CDA3") && !tagged(b, "CDA4")) return false;
    Reader r{b, 4}; if (r.num() != 16 + static_cast<uint8_t>(kind)) return false;
    p.object_id = r.str(); bool has_borrow = b[3] == '2', has_barrier = false;
    if (b[3] == '3') { const auto flag = r.num(1); if (flag > 1) return false; has_barrier = true; has_borrow = flag == 1; }
    if (b[3] == '4') { const auto flag = r.num(1); if (flag > 1) return false; p.named_child = has_borrow = true; has_barrier = flag == 1; }
    if (has_borrow) { DirectoryBorrowBinding parent; if (!borrow(r.blob(), parent)) return false; p.borrowed_parent = std::move(parent); }
    if (has_barrier) { CleanupBarrierRef barrier; barrier.resource = r.num(); barrier.object = r.str(); p.cleanup_barrier = std::move(barrier); }
    p.process = r.process(); p.parent = r.path(); p.leaf = r.path(); const auto count = r.num(1); if (count > 64) return false;
    for (size_t n = 0; n < count; ++n) { DirectoryAnchor a; a.handle = r.num(); a.identity = r.id(); p.anchors.push_back(a); }
    Bytes out; return r.done() && encode_control_cleanup_directory_preparation(p, kind, out, nullptr) && out == b;
}
bool directory_intent(const Bytes& b, DirectoryIntent& p) {
    if (!tagged(b, "CDI1")) return false;
    Reader r{b, 4}; p.object_id = r.str(); p.sequence = r.num(); p.api = static_cast<DirectoryApi>(r.num(1)); p.handle = r.num();
    p.anchor = static_cast<uint32_t>(r.num(4)); const auto cleanup = r.num(1); p.cleanup = cleanup != 0; Bytes out;
    return cleanup <= 1 && r.done() && encode_control_cleanup_directory_intent(p, out, nullptr) && out == b;
}
bool directory_result(const Bytes& b, DirectoryResult& p) {
    if (!tagged(b, "CDR1")) return false;
    Reader r{b, 4}; p.sequence = r.num(); p.api = static_cast<DirectoryApi>(r.num(1)); p.executed = static_cast<uint8_t>(r.num(1));
    p.handle = r.num(); p.information = r.num(); p.io_status = static_cast<uint32_t>(r.num(4));
    for (unsigned n = 0; n < 4; ++n) { p.values[n] = static_cast<uint32_t>(r.num(4)); p.errors[n] = static_cast<uint32_t>(r.num(4)); }
    p.identity = r.id(); Bytes out; return r.done() && encode_control_cleanup_directory_result(p, out, nullptr) && out == b;
}
bool intent(const Bytes& b, FileObjectIntent& p) {
    if (!tagged(b, "CFI1")) return false;
    Reader r{b, 4}; p.object_id = r.str(); p.sequence = r.num(); p.api = static_cast<FileObjectApi>(r.num(1));
    p.handle = r.num(); p.anchor = static_cast<uint32_t>(r.num(4)); const auto cleanup = r.num(1); p.cleanup = cleanup != 0;
    p.offset = r.num(); p.requested = static_cast<uint32_t>(r.num(4)); const auto replace = r.num(1); p.replace = replace != 0;
    p.leaf = r.path(); p.digest = r.array<32>(); Bytes out;
    return cleanup <= 1 && replace <= 1 && r.done() && encode_control_cleanup_file_intent(p, out, nullptr) && out == b;
}
bool result(const Bytes& b, FileObjectResult& p) {
    if (!tagged(b, "CFR1")) return false;
    Reader r{b, 4}; p.sequence = r.num(); p.api = static_cast<FileObjectApi>(r.num(1)); p.executed = static_cast<uint8_t>(r.num(1));
    p.handle = r.num(); p.information = r.num(); p.io_status = static_cast<uint32_t>(r.num(4)); p.transferred = static_cast<uint32_t>(r.num(4)); p.position = r.num(); p.length = r.num();
    for (unsigned n = 0; n < 5; ++n) { p.values[n] = static_cast<uint32_t>(r.num(4)); p.errors[n] = static_cast<uint32_t>(r.num(4)); }
    p.identity = r.id(); p.digest = r.array<32>(); p.name = r.path(); Bytes out;
    return r.done() && encode_control_cleanup_file_result(p, out, nullptr) && out == b;
}
struct Pair { const ControlCleanupRecord* intent = nullptr; const ControlCleanupRecord* result = nullptr; bool not_submitted = false; };
bool pairs(const ControlCleanupResourceHistory& h, std::vector<Pair>& out) {
    const ControlCleanupRecord* pending = nullptr;
    for (const auto& r : h.records()) {
        if (r.kind == Kind::Intent || r.kind == Kind::CleanupIntent) {
            if (pending) return false; pending = &r;
        } else if (r.kind == Kind::Result || r.kind == Kind::NotSubmitted) {
            // Original no-submit evidence may follow a failed pre-publication
            // Intent without a final Intent record. It is never an API return.
            if (!pending && r.kind == Kind::NotSubmitted) { out.push_back({&r, nullptr, true}); continue; }
            if (!pending || pending->effect_sequence != r.effect_sequence) return false;
            if (r.kind == Kind::NotSubmitted) { if (r.data != pending->data) return false; out.push_back({pending, nullptr, true}); }
            else out.push_back({pending, &r});
            pending = nullptr;
        }
    }
    if (pending) out.push_back({pending, nullptr}); return true;
}
bool plain(const DirectoryIdentity& i) {
    return i.created && i.links == 1 && !(i.attributes & (0x10 | 0x400)) && std::any_of(i.file_id.begin(), i.file_id.end(), [](auto b) { return b; });
}
bool nt_ok(uint32_t value) { return static_cast<int32_t>(value) >= 0 && value != 0x103; }
struct Flush { Bytes proof; DirectoryIdentity identity; uint64_t position = 0, global = 0, first_data = 0; };
// Reconstruct only the original pre-publication data phase. Later cleanup is
// still canonically decoded, but cannot generate another prefix proof.
bool native(const ControlCleanupResourceHistory& h, const FileObjectPreparation& p, bool sidecar, std::map<uint64_t, Flush>& flushes) {
    std::vector<Pair> records; if (!pairs(h, records)) return false;
    uint64_t handle = 0, position = 0, first_data = 0;
    DirectoryIdentity original;
    bool identity_known = false, position_known = true, data_phase = true, metadata_written = false;
    Bytes metadata_bytes; if (sidecar && !encode_file_receive_sidecar(*p.sidecar_binding, metadata_bytes, nullptr)) return false;
    for (const auto& pair : records) {
        FileObjectIntent i; if (!intent(pair.intent->data, i) || i.sequence != pair.intent->effect_sequence || i.object_id != p.object_id ||
            (pair.intent->kind != Kind::NotSubmitted && i.cleanup != (pair.intent->kind == Kind::CleanupIntent))) return false;
        if (!pair.result) continue;
        FileObjectResult r; if (!result(pair.result->data, r) || r.sequence != i.sequence || r.api != i.api ||
            (i.api != FileObjectApi::Open && i.api != FileObjectApi::Probe && r.handle != i.handle)) return false;
        if (!data_phase) continue;
        if (i.api == FileObjectApi::Open) {
            if (i.sequence != 1 || i.handle != p.borrowed_parent->root.handle || handle) return false;
            if (!nt_ok(r.values[0]) || !nt_ok(r.io_status) || r.information != 2 || !r.handle || r.handle == UINT64_MAX || r.handle == i.handle) { data_phase = false; continue; }
            handle = r.handle; continue;
        }
        if (!handle || i.handle != handle) return false;
        if (i.api == FileObjectApi::QueryIdentity) {
            if (r.values[0] && r.values[1] && r.values[2]) {
                if (!plain(r.identity) || r.length > INT64_MAX || (identity_known && !original.same_object(r.identity)) || (!identity_known && r.length)) return false;
                original = r.identity; identity_known = true;
            }
        } else if (i.api == FileObjectApi::Write || i.api == FileObjectApi::Read || i.api == FileObjectApi::Seek) {
            if (!identity_known || !position_known || (!sidecar && i.api != FileObjectApi::Write) ||
                (i.api != FileObjectApi::Seek && i.offset != position)) return false;
            if (i.api == FileObjectApi::Seek) { position_known = r.values[0] != 0; if (position_known) { if (r.position != i.offset) return false; position = r.position; } }
            else {
                if (r.transferred > i.requested || position > uint64_t(INT64_MAX) - r.transferred) return false;
                if (!sidecar && (position > p.receive_binding->offer.size || i.requested > p.receive_binding->offer.size - position)) return false;
                if (sidecar && i.api == FileObjectApi::Write && (metadata_written || position || i.requested != metadata_bytes.size() || i.digest != digest(metadata_bytes))) return false;
                if (!sidecar && !first_data) first_data = pair.intent->sequence;
                if (r.values[0]) { position += r.transferred; if (sidecar && i.api == FileObjectApi::Write && r.transferred == metadata_bytes.size()) metadata_written = true; }
                else position_known = false;
            }
        } else if (i.api == FileObjectApi::Flush) {
            if (!identity_known) return false;
            if (!sidecar && !first_data) first_data = pair.intent->sequence;
            if (!r.values[0] || !position_known || (sidecar && (!metadata_written || position != metadata_bytes.size()))) continue;
            Flush f; f.identity = original; f.position = position; f.global = pair.result->sequence; f.first_data = first_data;
            f.proof = sidecar ? Bytes{'C','S','F','1'} : Bytes{'C','P','F','1'};
            number(f.proof, h.resource_id()); text(f.proof, p.object_id); hash(f.proof, h.resource().prepared); identity(f.proof, original);
            if (!sidecar) number(f.proof, position); number(f.proof, i.sequence);
            if (!sidecar) { hash(f.proof, pair.intent->data); hash(f.proof, pair.result->data); }
            flushes.emplace(i.sequence, std::move(f));
        } else data_phase = false;
    }
    return true;
}
bool original_context(const FileObjectPreparation& p, const ControlCleanupContext& c, uint64_t resource) {
    return p.process == DirectoryProcess{c.process_id, c.os_session_id, c.process_created, c.store.owner_sid} &&
        p.borrowed_parent && p.borrowed_parent->child.resource == resource;
}
bool same_point(const ControlCleanupResourceHistory& a, const ControlCleanupResourceHistory& b) {
    return a.context() == b.context() && a.sequence() == b.sequence() && a.head() == b.head();
}
uint64_t prepared_at(const ControlCleanupResourceHistory& h) {
    for (const auto& r : h.records()) if (r.kind == Kind::Prepare || r.kind == Kind::PrepareCleanup) return r.sequence;
    return 0;
}
bool intervening_native_effect(const ControlCleanupResourceHistory& h, uint64_t after, uint64_t before) {
    return std::any_of(h.records().begin(), h.records().end(), [&](const auto& r) {
        return r.sequence > after && r.sequence < before && (r.kind == Kind::Intent || r.kind == Kind::CleanupIntent || r.kind == Kind::NotSubmitted);
    });
}
struct Lineage {
    const std::shared_ptr<ControlCleanupJournal>& journal;
    const ControlCleanupResourceHistory& logical;
    std::map<uint64_t, std::shared_ptr<const ControlCleanupResourceHistory>> histories;
    std::set<uint64_t> visiting;
    std::shared_ptr<const ControlCleanupJournalHistory> source;
    ControlCleanupResourceKind kind = ControlCleanupResourceKind::ClipboardStaging;
    std::shared_ptr<const ControlCleanupResourceHistory> get(uint64_t resource) {
        const auto found = histories.find(resource); if (found != histories.end()) return found->second;
        auto h = source ? source->resource_history(logical.context().session_id, resource, nullptr) : journal->resource_history(logical.context().session_id, resource, nullptr);
        if (!h || !same_point(logical, *h) || h->resource().kind != kind) return {};
        histories.emplace(resource, h); return h;
    }
    bool member(const CleanupBarrierRef& barrier, uint64_t resource, const std::string& object, uint8_t kind, uint64_t before) {
        const auto h = get(barrier.resource); if (!h || !tagged(h->resource().prepared, "CBP1")) return false;
        Reader p{h->resource().prepared, 4}; const auto id = p.num(); const auto object_nonce = p.str(); const auto generation = p.num(); const auto scope = p.num(1);
        if (!p.done() || id != barrier.resource || object_nonce != barrier.object || !generation || scope != static_cast<uint8_t>(this->kind)) return false;
        Bytes expected{'C','B','I','1'}; number(expected, resource); text(expected, object); number(expected, kind, 1);
        std::vector<Pair> registrations;
        if (!pairs(*h, registrations)) return false;
        bool matched = false; std::set<uint64_t> resources; std::set<std::string> objects;
        for (const auto& pair : registrations) {
            if (pair.intent->kind != Kind::Intent || !tagged(pair.intent->data, "CBI1")) return false;
            Reader r{pair.intent->data, 4}; const auto member_resource = r.num(); const auto member_object = r.str(); const auto member_kind = r.num(1);
            if (!r.done() || member_resource < 64 || member_resource == barrier.resource || !nonce(member_object) || member_object == barrier.object ||
                member_kind < 1 || member_kind > 5 || !resources.insert(member_resource).second || !objects.insert(member_object).second) return false;
            auto returned = pair.intent->data; returned[2] = 'R';
            if (pair.result && pair.result->data != returned) return false;
            if (pair.result && pair.intent->data == expected && pair.result->sequence < before) matched = true;
        }
        return matched;
    }
    bool parent(const DirectoryBorrowBinding& binding, const CleanupBarrierRef& barrier, uint64_t child_prepared, unsigned depth = 0) {
        if (depth >= 64 || !visiting.insert(binding.parent_resource).second) return false;
        const auto lease = get(binding.resource), directory = get(binding.parent_resource);
        Bytes encoded; if (!encode_directory_borrow_binding(binding, encoded, nullptr)) return false;
        Bytes expected{'C','L','P','1'}; number(expected, encoded.size(), 2); expected.insert(expected.end(), encoded.begin(), encoded.end());
        if (!lease || !directory || lease->resource().prepared != expected || !prepared_at(*lease) || prepared_at(*lease) >= child_prepared) return false;
        DirectoryPreparation origin;
        if (!directory_preparation(directory->resource().prepared, origin, kind) || origin.object_id != binding.parent_object || origin.process != binding.process ||
            origin.cleanup_barrier != barrier || (std::filesystem::path(origin.parent) / origin.leaf).wstring() != binding.path ||
            !prepared_at(*directory) || prepared_at(*directory) >= prepared_at(*lease) ||
            !member(barrier, binding.parent_resource, binding.parent_object, 1, prepared_at(*directory))) return false;
        if (origin.borrowed_parent && !parent(*origin.borrowed_parent, barrier, prepared_at(*directory), depth + 1)) return false;
        std::vector<Pair> effects; if (!pairs(*directory, effects)) return false;
        uint64_t created = 0; bool identity_known = false;
        for (const auto& pair : effects) {
            if (pair.intent->sequence >= prepared_at(*lease)) break;
            DirectoryIntent i; DirectoryResult r;
            if (!directory_intent(pair.intent->data, i) || i.object_id != origin.object_id || i.sequence != pair.intent->effect_sequence ||
                !pair.result || pair.result->sequence >= prepared_at(*lease) || !directory_result(pair.result->data, r) || r.sequence != i.sequence || r.api != i.api) return false;
            if (i.api == DirectoryApi::Create) {
                const auto parent_handle = origin.borrowed_parent ? origin.borrowed_parent->root.handle : origin.anchors.back().handle;
                if (created || i.sequence != 1 || i.handle != parent_handle || !nt_ok(r.values[0]) || !nt_ok(r.io_status) || r.information != 2 ||
                    r.handle != binding.root.handle || r.handle == parent_handle) return false;
                created = r.handle;
            } else if (i.api == DirectoryApi::QueryIdentity) {
                if (!created || i.handle != created || r.handle != created || !r.values[0] || !r.values[1] || r.identity != binding.root.identity) return false;
                identity_known = true;
            } else return false;
        }
        for (const auto& record : directory->records()) if ((record.kind == Kind::Retire || record.kind == Kind::Abandon || record.kind == Kind::Verify) && record.sequence < prepared_at(*lease)) return false;
        visiting.erase(binding.parent_resource); return created && identity_known;
    }
};
} // namespace

struct ControlCleanupReceiveHistory::Impl {
    std::shared_ptr<const ControlCleanupResourceHistory> logical, payload, sidecar;
    std::vector<std::shared_ptr<const ControlCleanupResourceHistory>> lineage;
    FileObjectPreparation payload_preparation, sidecar_preparation;
    FileReceiveCheckpoint checkpoint;
    DirectoryIdentity payload_identity, sidecar_identity;
    Bytes proof;
    uint64_t count = 0;
    bool unresolved = false, final_digest = false, verified_terminal = false, discarded_terminal = false;
    bool publication_attempted = false, recovery_alias_present = false;
};
ControlCleanupReceiveHistory::ControlCleanupReceiveHistory(std::shared_ptr<const Impl> p) : impl_(std::move(p)) {}
std::shared_ptr<const ControlCleanupReceiveHistory> ControlCleanupReceiveHistory::read(
    const std::shared_ptr<ControlCleanupJournal>& journal, const std::string& session, uint64_t receiver, uint64_t ordinal, std::string* error) {
    if (error) error->clear();
    auto reject = [&](const char* message) -> std::shared_ptr<const ControlCleanupReceiveHistory> { fail(error, message); return {}; };
    if (!journal || ordinal > kMaxReceiveCheckpoints) return reject("invalid original checkpoint history request");
    auto p = std::make_shared<Impl>(); p->logical = journal->resource_history(session, receiver, error); if (!p->logical) return {};
    const auto& logical = *p->logical;
    if (logical.resource().kind != ControlCleanupResourceKind::ClipboardStaging || !tagged(logical.resource().prepared, "CRP2"))
        return reject("original receiver has no required-sidecar preparation");
    FileReceiveBinding receive; const Bytes encoded(logical.resource().prepared.begin() + 4, logical.resource().prepared.end());
    if (!binding(encoded, receive) || receive.resource != receiver) return reject("original receiver binding is not canonical or exact");
    p->payload = journal->resource_history(session, receive.file_resource, error); if (!p->payload) return {};
    if (!same_point(logical, *p->payload) || p->payload->resource().kind != ControlCleanupResourceKind::ClipboardStaging ||
        !preparation(p->payload->resource().prepared, p->payload_preparation) || p->payload_preparation.receive_binding != receive ||
        !original_context(p->payload_preparation, logical.context(), receive.file_resource)) return reject("original payload history has a different context, chain or receiver preparation");
    // Discover metadata only from original canonical preparations, never a
    // sidecar path supplied by a caller or a filesystem scan.
    const auto sessions = journal->sessions();
    const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& value) { return value.context == logical.context(); });
    if (s == sessions.end()) return reject("original receiver session disappeared during reconstruction");
    for (const auto& resource : s->resources) {
        if (resource.kind != ControlCleanupResourceKind::ClipboardStaging || !tagged(resource.prepared, "CFO5")) continue;
        FileObjectPreparation candidate; if (!preparation(resource.prepared, candidate)) return reject("original sidecar preparation is malformed");
        if (candidate.sidecar_binding->receive != receive) continue;
        if (p->sidecar) return reject("original receiver has ambiguous sidecar resources");
        p->sidecar = journal->resource_history(session, resource.id, error); if (!p->sidecar) return {};
        if (!same_point(logical, *p->sidecar) || p->sidecar->resource().prepared != resource.prepared || !original_context(candidate, logical.context(), resource.id))
            return reject("original sidecar history has a different context, chain or preparation");
        p->sidecar_preparation = std::move(candidate);
    }
    if (!p->sidecar) return reject("original checkpoint lacks its exact sidecar history");
    Lineage lineage{journal, logical};
    if (!lineage.parent(*p->payload_preparation.borrowed_parent, receive.barrier, prepared_at(*p->payload)) ||
        !lineage.parent(*p->sidecar_preparation.borrowed_parent, receive.barrier, prepared_at(*p->sidecar)) ||
        !lineage.member(receive.barrier, receive.file_resource, receive.file_object, 2, prepared_at(*p->payload)) ||
        !lineage.member(receive.barrier, p->sidecar->resource_id(), p->sidecar_preparation.object_id, 2, prepared_at(*p->sidecar)))
        return reject("original checkpoint lacks its exact independent parent, borrow or lifetime membership history");
    for (auto& [resource, history] : lineage.histories) p->lineage.push_back(std::move(history));
    const auto& metadata = *p->sidecar_preparation.sidecar_binding;
    std::map<uint64_t, Flush> payload_flushes, sidecar_flushes;
    if (!native(*p->payload, p->payload_preparation, false, payload_flushes) || !native(*p->sidecar, p->sidecar_preparation, true, sidecar_flushes) ||
        metadata.payload_preparation != digest(p->payload->resource().prepared) || metadata.payload_parent != p->payload_preparation.parent)
        return reject("original native history or sidecar payload link is invalid");
    std::vector<Pair> effects; if (!pairs(logical, effects)) return reject("original logical confirmation history is incomplete");
    bool sidecar_ack = false, selected = false, final_digest_matches = false;
    uint64_t sidecar_global = 0, last_offset = 0, last_flush = 0;
    Bytes previous, sidecar_proof, digest_intent, latest_checkpoint_result;
    FileReceiveCheckpoint latest_checkpoint;
    for (const auto& pair : effects) {
        if (!pair.result) { p->unresolved = true; continue; }
        if (pair.intent->kind != Kind::Intent) return reject("original receiver used an unexpected cleanup confirmation");
        if (!sidecar_ack) {
            if (pair.intent->effect_sequence != 1) return reject("original sidecar acknowledgment is not first");
            Bytes expected{'C','R','S','1'}; hash(expected, encoded);
            const Flush* match = nullptr;
            for (const auto& [sequence, flush] : sidecar_flushes) {
                auto test = expected; hash(test, flush.proof); if (test == pair.intent->data && flush.global < pair.intent->sequence) { if (match) return reject("ambiguous original sidecar Flush proof"); match = &flush; }
            }
            if (!match) return reject("original sidecar acknowledgment has no exact native Write/Flush proof");
            Bytes acknowledgment{'C','R','A','1'}; hash(acknowledgment, pair.intent->data);
            if (acknowledgment != pair.result->data) return reject("original sidecar acknowledgment changed its intent");
            p->sidecar_identity = match->identity; sidecar_proof = match->proof;
            sidecar_global = pair.result->sequence; sidecar_ack = true; continue;
        }
        if (p->final_digest) return reject("original receiver has an effect after final digest");
        if (tagged(pair.intent->data, "CCI1")) {
            Reader r{pair.intent->data, 4}; FileReceiveCheckpoint cp; const auto encoded_checkpoint = r.blob(); const auto native_proof = r.blob(); const auto previous_hash = r.array<32>();
            const auto found = decode_checkpoint(encoded_checkpoint, cp) ? payload_flushes.find(cp.flush_sequence) : payload_flushes.end();
            Bytes acknowledgment{'C','C','R','1'}; hash(acknowledgment, pair.intent->data);
            if (!r.done() || cp.binding != receive || cp.ordinal != p->count + 1 || pair.intent->effect_sequence != cp.ordinal + 1 ||
                (p->count && (cp.offset <= last_offset || cp.flush_sequence <= last_flush)) || previous_hash != digest(previous) || acknowledgment != pair.result->data ||
                found == payload_flushes.end() || found->second.proof != native_proof || found->second.position != cp.offset ||
                found->second.identity != metadata.payload_identity || found->second.global >= pair.intent->sequence || found->second.first_data <= sidecar_global ||
                intervening_native_effect(*p->payload, found->second.global, pair.intent->sequence))
                return reject("original checkpoint chain does not match its exact prefix and native Flush history");
            ++p->count; last_offset = cp.offset; last_flush = cp.flush_sequence; previous = pair.result->data;
            latest_checkpoint = cp; latest_checkpoint_result = pair.result->data;
            if (!ordinal || ordinal == cp.ordinal) {
                p->checkpoint = cp; p->payload_identity = found->second.identity; p->proof = {'C','C','P','1'};
                number(p->proof, pair.intent->data.size(), 2); p->proof.insert(p->proof.end(), pair.intent->data.begin(), pair.intent->data.end());
                p->proof.insert(p->proof.end(), pair.result->data.begin(), pair.result->data.end()); selected = true;
            }
        } else if (tagged(pair.intent->data, "CRI1")) {
            Reader r{pair.intent->data, 4}; const auto binding_hash = r.array<32>(); const auto size = r.num(); const auto bytes = r.array<32>();
            Bytes acknowledgment{'C','R','R','1', static_cast<uint8_t>(size == receive.offer.size && bytes == receive.offer.digest)}; hash(acknowledgment, pair.intent->data);
            if (!r.done() || binding_hash != digest(encoded) || acknowledgment != pair.result->data || pair.intent->effect_sequence != p->count + 2)
                return reject("original final digest history is not canonical or ordered");
            p->final_digest = true; final_digest_matches = size == receive.offer.size && bytes == receive.offer.digest;
            digest_intent = pair.intent->data;
        } else return reject("unknown original receiver confirmation format");
    }
    if (!selected) return reject("requested original checkpoint has no acknowledged durable confirmation");
    p->unresolved = p->unresolved || logical.resource().effect_pending || p->payload->resource().effect_pending || p->sidecar->resource().effect_pending;
    for (const auto& h : p->lineage) {
        p->unresolved = p->unresolved || h->resource().effect_pending;
        if (!journal->history_current(*h)) return reject("original checkpoint lineage advanced during reconstruction");
    }
    for (const auto& record : p->payload->records()) {
        if (record.kind != Kind::Intent && record.kind != Kind::CleanupIntent && record.kind != Kind::NotSubmitted) continue;
        FileObjectIntent native_intent;
        if (!intent(record.data, native_intent)) return reject("original receive payload has a malformed native operation");
        p->publication_attempted = p->publication_attempted || native_intent.api == FileObjectApi::Publish;
    }
    const auto snapshot = journal->store_history(error);
    if (!snapshot || snapshot->sequence() != logical.sequence() || snapshot->head() != logical.head())
        return reject("original receive tree advanced during reconstruction");
    for (const auto& record : snapshot->records()) if (record.operation.claim &&
        (record.operation.kind == Kind::ReceiveResumeClaim || record.operation.kind == Kind::ReceiveRestartClaim) &&
        record.operation.claim->original_session == session && record.operation.claim->original_file == receive.file_resource)
        p->recovery_alias_present = true;
    if (logical.resource().disposition == ControlCleanupDisposition::Verified && sidecar_ack && !p->unresolved && p->count) {
        Bytes terminal{'C','R','T','1'}; hash(terminal, encoded);
        number(terminal, 1, 1); number(terminal, p->final_digest, 1); hash(terminal, p->final_digest ? digest_intent : Bytes{});
        number(terminal, p->final_digest, 1); number(terminal, final_digest_matches, 1);
        if (receive.sidecar_required) {
            terminal[3] = '2'; number(terminal, 1, 1); number(terminal, 1, 1); hash(terminal, sidecar_proof);
        }
        terminal[3] = '3'; number(terminal, p->count); hash(terminal, latest_checkpoint_result);
        number(terminal, 1, 1); number(terminal, latest_checkpoint.ordinal); number(terminal, latest_checkpoint.offset);
        number(terminal, latest_checkpoint.flush_sequence); terminal.insert(terminal.end(), latest_checkpoint.prefix_digest.begin(), latest_checkpoint.prefix_digest.end());
        number(terminal, 1, 1); number(terminal, 1, 1); number(terminal, 1, 1);
        if (terminal == logical.resource().retirement_evidence) {
            p->verified_terminal = p->final_digest && final_digest_matches;
            p->discarded_terminal = !p->publication_attempted && !p->recovery_alias_present && (!p->final_digest || !final_digest_matches);
        }
    }
    if (!journal->history_current(*snapshot) || !journal->history_current(logical) ||
        !journal->history_current(*p->payload) || !journal->history_current(*p->sidecar))
        return reject("original checkpoint chain advanced during reconstruction; read again at one chain point");
    return std::shared_ptr<const ControlCleanupReceiveHistory>(new const ControlCleanupReceiveHistory(std::move(p)));
}
const ControlCleanupContext& ControlCleanupReceiveHistory::context() const { return impl_->logical->context(); }
const FileReceiveCheckpoint& ControlCleanupReceiveHistory::checkpoint() const { return impl_->checkpoint; }
const DirectoryIdentity& ControlCleanupReceiveHistory::payload_identity() const { return impl_->payload_identity; }
const DirectoryIdentity& ControlCleanupReceiveHistory::sidecar_identity() const { return impl_->sidecar_identity; }
const DirectoryIdentity& ControlCleanupReceiveHistory::payload_parent_identity() const { return impl_->payload_preparation.borrowed_parent->root.identity; }
const DirectoryIdentity& ControlCleanupReceiveHistory::sidecar_parent_identity() const { return impl_->sidecar_preparation.borrowed_parent->root.identity; }
const std::wstring& ControlCleanupReceiveHistory::payload_parent() const { return impl_->payload_preparation.parent; }
const std::wstring& ControlCleanupReceiveHistory::payload_leaf() const { return impl_->payload_preparation.leaf; }
const std::wstring& ControlCleanupReceiveHistory::sidecar_parent() const { return impl_->sidecar_preparation.parent; }
const std::wstring& ControlCleanupReceiveHistory::sidecar_leaf() const { return impl_->sidecar_preparation.leaf; }
uint64_t ControlCleanupReceiveHistory::sidecar_resource() const { return impl_->sidecar->resource_id(); }
uint64_t ControlCleanupReceiveHistory::acknowledged_checkpoints() const { return impl_->count; }
uint64_t ControlCleanupReceiveHistory::chain_sequence() const { return impl_->logical->sequence(); }
const Digest& ControlCleanupReceiveHistory::chain_head() const { return impl_->logical->head(); }
const std::string& ControlCleanupReceiveHistory::recovery_session() const { return impl_->logical->resource().recovery_session; }
Bytes ControlCleanupReceiveHistory::sidecar_bytes() const {
    Bytes bytes;
    if (impl_->sidecar_preparation.sidecar_binding) encode_file_receive_sidecar(*impl_->sidecar_preparation.sidecar_binding, bytes, nullptr);
    return bytes;
}
bool ControlCleanupReceiveHistory::unresolved_effects() const { return impl_->unresolved; }
bool ControlCleanupReceiveHistory::final_digest_observed() const { return impl_->final_digest; }
bool ControlCleanupReceiveHistory::original_data_open() const {
    auto untouched = [](const ControlCleanupResourceHistory& h) {
        if (h.resource().disposition != ControlCleanupDisposition::Open) return false;
        for (const auto& record : h.records()) if (record.kind == Kind::Intent || record.kind == Kind::CleanupIntent) {
            FileObjectIntent i;
            if (!intent(record.data, i) || i.api == FileObjectApi::Publish || i.api == FileObjectApi::Delete || i.api == FileObjectApi::Close || i.api == FileObjectApi::QueryName) return false;
        }
        return true;
    };
    return !impl_->logical->session_ended() && impl_->logical->resource().disposition == ControlCleanupDisposition::Open &&
        !impl_->unresolved && !impl_->final_digest && untouched(*impl_->payload) && untouched(*impl_->sidecar) &&
        std::all_of(impl_->lineage.begin(), impl_->lineage.end(), [](const auto& h) {
            return !h->session_ended() && h->resource().disposition == ControlCleanupDisposition::Open && !h->resource().effect_pending;
        });
}
bool ControlCleanupReceiveHistory::independently_terminalizable() const {
    const auto disposition = impl_->logical->resource().disposition;
    if (impl_->unresolved || impl_->logical->session_ended() || impl_->logical->resource().effect_pending ||
        impl_->payload->resource().disposition == ControlCleanupDisposition::Abandoned ||
        impl_->sidecar->resource().disposition == ControlCleanupDisposition::Abandoned) return false;
    if (disposition == ControlCleanupDisposition::Open) return impl_->final_digest && std::all_of(impl_->lineage.begin(), impl_->lineage.end(), [](const auto& h) {
        return !h->session_ended() && h->resource().disposition == ControlCleanupDisposition::Open && !h->resource().effect_pending;
    });
    if (disposition != ControlCleanupDisposition::Verified || (!impl_->verified_terminal && !impl_->discarded_terminal)) return false;
    return std::all_of(impl_->lineage.begin(), impl_->lineage.end(), [](const auto& h) {
        return !h->session_ended() && h->resource().disposition != ControlCleanupDisposition::Abandoned &&
            !h->resource().effect_pending && (h->resource().disposition != ControlCleanupDisposition::Verified ||
                !h->resource().retirement_evidence.empty());
    });
}
bool ControlCleanupReceiveHistory::preserved_for_claim(const ControlCleanupJournal& journal, const std::string& owner) const {
    return journal.history_preserved(*impl_->logical, owner) && journal.history_preserved(*impl_->payload, owner) &&
        journal.history_preserved(*impl_->sidecar, owner) && std::all_of(impl_->lineage.begin(), impl_->lineage.end(),
            [&](const auto& h) { return journal.history_preserved(*h, {}); });
}
bool ControlCleanupReceiveHistory::current(const ControlCleanupJournal& journal) const {
    return journal.history_current(*impl_->logical) && journal.history_current(*impl_->payload) && journal.history_current(*impl_->sidecar) &&
        std::all_of(impl_->lineage.begin(), impl_->lineage.end(), [&](const auto& h) { return journal.history_current(*h); });
}
bool ControlCleanupReceiveHistory::transferred_for_claim(const ControlCleanupJournal& journal, const std::string& before, const std::string& after) const {
    return journal.history_fenced(*impl_->logical, before, after) && journal.history_fenced(*impl_->payload, before, after) &&
        journal.history_fenced(*impl_->sidecar, before, after) && std::all_of(impl_->lineage.begin(), impl_->lineage.end(),
            [&](const auto& h) { return journal.history_preserved(*h, {}); });
}
const Bytes& ControlCleanupReceiveHistory::evidence() const { return impl_->proof; }
} // namespace chast

namespace chast {
namespace {
bool native_preparation(const ControlCleanupResourceHistory& h, FileObjectPreparation& p) {
    const auto& b = h.resource().prepared;
    if (tagged(b, "CFO7") || tagged(b, "CFO8")) {
        Reader r{b, 4}; const auto inner = r.blob(4); const auto claim_hash = r.array<32>(); const auto sidecar = r.num(1);
        if (!r.done() || sidecar > 1 || !tagged(inner, "CFO1") || !file_preparation(inner, h.resource().kind, p)) return false;
        // Its exact claim bytes are in the same containing source session.
        // Validated by the complete caller below, not a serialized grant.
        return p.mode == (tagged(b, "CFO8") && !sidecar ? FileObjectMode::Resume : FileObjectMode::Source) &&
            claim_hash != Digest{};
    }
    return file_preparation(b, h.resource().kind, p);
}
struct NativeFileFacts {
    FileObjectIdentity id;
    bool known = false, unknown = false, publication = false;
    std::vector<std::wstring> names;
};
bool native_file_facts(const ControlCleanupResourceHistory& h, const FileObjectPreparation& p, NativeFileFacts& facts) {
    std::vector<Pair> operations; if (!pairs(h, operations)) return false;
    uint64_t handle = 0, probe = 0; std::vector<uint64_t> anchors; for (const auto& a : p.anchors) anchors.push_back(a.handle);
    for (const auto& pair : operations) {
        FileObjectIntent i; FileObjectResult r;
        if (!intent(pair.intent->data, i) || i.object_id != p.object_id || i.sequence != pair.intent->effect_sequence ||
            i.cleanup != (pair.intent->kind == Kind::CleanupIntent || (pair.intent->kind == Kind::NotSubmitted && i.cleanup))) return false;
        if (pair.not_submitted) continue;
        const auto parent = p.borrowed_parent ? p.borrowed_parent->root.handle : p.anchors.back().handle;
        if (i.api == FileObjectApi::Open) { if (handle || i.handle != parent) return false; }
        else if (i.api == FileObjectApi::CloseAnchor) { if (i.anchor >= anchors.size() || !anchors[i.anchor] || i.handle != anchors[i.anchor]) return false; }
        else if (i.api == FileObjectApi::Probe) { if (probe || i.handle) return false; }
        else if (i.api == FileObjectApi::CloseProbe) { if (!probe || i.handle != probe) return false; }
        else if (!handle || i.handle != handle) return false;
        if (i.api == FileObjectApi::Publish) {
            if (!writable_file_object(p.mode) || (p.mode != FileObjectMode::Temporary && i.replace) || !handle || i.handle != handle) return false;
            facts.publication = true; facts.names.push_back(i.leaf);
        }
        if (!pair.result) { facts.unknown = true; continue; }
        if (!result(pair.result->data, r) || r.sequence != i.sequence || r.api != i.api) return false;
        if (i.api == FileObjectApi::Open) {
            if (nt_ok(r.values[0]) && nt_ok(r.io_status)) {
                if (r.information != (temporary_file_object(p.mode) ? 2 : 1) || !r.handle || r.handle == parent ||
                    std::find(anchors.begin(), anchors.end(), r.handle) != anchors.end()) return false;
                handle = r.handle;
            } else if (r.handle) return false;
        } else if (i.api == FileObjectApi::CloseAnchor) {
            if (i.anchor >= anchors.size() || i.handle != anchors[i.anchor] || r.handle != i.handle) return false;
            if (r.values[0]) anchors[i.anchor] = 0;
        } else if (i.api == FileObjectApi::Probe) {
            if (r.values[0]) probe = r.values[4] ? 0 : r.handle;
        } else if (i.api == FileObjectApi::CloseProbe) {
            if (r.handle != probe) return false;
            if (r.values[0]) probe = 0;
        } else {
            if (!handle || i.handle != handle || r.handle != handle) return false;
            if (i.api == FileObjectApi::QueryIdentity && r.values[0] && r.values[1] && r.values[2]) {
                // Reopened sources/resume owners can legitimately observe
                // multiple links for their independent Close. This records
                // facts only; a new deletion owner must query one link itself.
                const bool linked_source = (p.mode == FileObjectMode::Source || p.mode == FileObjectMode::Resume) &&
                    r.identity.created && r.identity.links && !(r.identity.attributes & (0x10 | 0x400)) && r.identity.file_id != std::array<uint8_t, 16>{};
                if ((!plain(r.identity) && !linked_source) || r.length > INT64_MAX || (facts.known && !facts.id.same_object(r.identity))) return false;
                facts.id = r.identity; facts.known = true;
            }
            if (i.api == FileObjectApi::Close && r.values[0]) handle = 0;
        }
    }
    facts.unknown |= h.resource().effect_pending;
    return true;
}
bool source_dependencies(Lineage& tree, const ControlCleanupResourceHistory& file, const FileObjectPreparation& prep,
    std::vector<std::shared_ptr<const ControlCleanupResourceHistory>>& histories) {
    if (!prep.source_binding) return true;
    const auto& b = *prep.source_binding; const auto& scope = b.access.binding;
    if (b.file_resource != file.resource_id() || b.file_object != prep.object_id || b.request.final_leaf != prep.leaf ||
        b.access.thread.process != prep.process || !prep.cleanup_barrier || b.barrier != *prep.cleanup_barrier) return false;
    const auto logical = tree.get(b.resource), access_scope_history = tree.get(scope.resource), restore = tree.get(scope.restore_resource), barrier = tree.get(b.barrier.resource);
    Bytes binding_bytes, scope_bytes;
    if (!encode_file_source_binding(b, binding_bytes, nullptr) || !encode_file_access_scope_preparation(b.access, scope_bytes, nullptr)) return false;
    Bytes expected{'C','S','P','2'}; hash(expected, binding_bytes); expected.insert(expected.end(), binding_bytes.begin(), binding_bytes.end());
    if (!logical || !access_scope_history || !restore || !barrier || logical->resource().prepared != expected ||
        access_scope_history->resource().prepared != scope_bytes || !prepared_at(*logical) || prepared_at(*logical) >= prepared_at(file) ||
        !tree.member(b.barrier, b.resource, b.object, 5, prepared_at(*logical)) ||
        !tree.member(b.barrier, scope.resource, scope.object, 4, prepared_at(*access_scope_history))) return false;
    const auto& restore_bytes = restore->resource().prepared;
    if (!tagged(restore_bytes, "CXP1")) return false;
    Reader restoration{restore_bytes, 4}; if (restoration.array<32>() != digest(scope_bytes)) return false;
    restoration.num(); const auto no_token = restoration.num(1); access_identity(restoration);
    if (!restoration.done() || no_token > 1 || !prepared_at(*restore) || prepared_at(*restore) >= prepared_at(file)) return false;
    std::shared_ptr<const ControlCleanupResourceHistory> token;
    for (const auto& session : tree.source->sessions()) if (session.context == file.context()) for (const auto& r : session.resources) {
        if (!tagged(r.prepared, "CAO1")) continue;
        Reader origin{r.prepared, 4}; FileAccessPreparation p; p.object = origin.str(); p.process = origin.process();
        const auto supplied = origin.num(1); p.supplied = supplied == 1; p.source = origin.num(); Bytes canonical;
        if (!origin.done() || supplied > 1 || !encode_file_access_preparation(p, canonical, nullptr) || canonical != r.prepared) return false;
        if (p.object != scope.borrow.owner) continue;
        if (token || p.process != prep.process || p.supplied != (scope.mode == FileAccessScopeMode::Impersonation)) return false;
        token = tree.get(r.id);
    }
    if (!token || prepared_at(*token) >= prepared_at(*access_scope_history)) return false;
    FileAccessIntent borrow_intent{scope.borrow.owner, 0, scope.borrow.handle, FileAccessApi::Borrow, false, scope.borrow};
    std::vector<Pair> token_calls; if (!pairs(*token, token_calls)) return false;
    bool borrowed = false;
    for (const auto& p : token_calls) {
        if (!tagged(p.intent->data, "CAI1") && !tagged(p.intent->data, "CAI2")) return false;
        Reader i{p.intent->data, 4}; const auto object = i.str(); const auto sequence = i.num(); const auto api = i.num(1);
        const auto handle = i.num(); const auto cleanup = i.num(1);
        if (object != scope.borrow.owner || sequence != p.intent->effect_sequence || cleanup > 1) return false;
        if (api != static_cast<uint8_t>(FileAccessApi::Borrow)) continue;
        FileAccessBorrowBinding binding; if (!access_borrow(i.blob(), binding) || !i.done()) return false;
        if (binding != scope.borrow) continue;
        borrow_intent.sequence = sequence; Bytes canonical;
        if (handle != scope.borrow.handle || cleanup || !encode_file_access_intent(borrow_intent, canonical, nullptr) || canonical != p.intent->data ||
            !p.result || p.result->sequence >= prepared_at(*access_scope_history)) return false;
        Reader r{p.result->data, 4}; FileAccessResult result; result.sequence = r.num(); result.api = static_cast<FileAccessApi>(r.num(1));
        result.executed = static_cast<uint8_t>(r.num(1)); result.handle = r.num();
        for (auto& value : result.values) value = static_cast<uint32_t>(r.num(4));
        for (auto& value : result.errors) value = static_cast<uint32_t>(r.num(4));
        result.required = static_cast<uint32_t>(r.num(4)); result.returned = static_cast<uint32_t>(r.num(4)); result.identity = access_identity(r);
        FileAccessBorrowBinding returned; if (!access_borrow(r.blob(), returned)) return false; result.borrow = returned; result.exit_evidence = r.blob();
        if (!r.done() || !encode_file_access_result(result, canonical, nullptr) || canonical != p.result->data || result.sequence != sequence ||
            result.api != FileAccessApi::Borrow || !result.values[0] || returned != scope.borrow) return false;
        borrowed = true;
    }
    if (!borrowed) return false;
    std::vector<Pair> calls, native; if (!pairs(*logical, calls) || !pairs(file, native)) return false;
    uint64_t hashed = 0, position = 0; Digest prefix{}; bool bound = false, started = false, finished = false;
    for (const auto& p : calls) {
        if (!tagged(p.intent->data, "CSI2")) return false;
        Reader i{p.intent->data, 4}; FileSourceIntent intent; intent.object = i.str(); intent.sequence = i.num();
        intent.api = static_cast<FileSourceApi>(i.num(1)); const auto cleanup = i.num(1); intent.cleanup = cleanup == 1;
        intent.native_sequence = i.num(); intent.handle = i.num(); intent.offset = i.num(); intent.requested = static_cast<uint32_t>(i.num(4)); Bytes canonical;
        if (!i.done() || cleanup > 1 || intent.object != b.object || intent.sequence != p.intent->effect_sequence ||
            !encode_file_source_intent(intent, canonical, nullptr) || canonical != p.intent->data) return false;
        if (p.not_submitted || !p.result) continue;
        if (!tagged(p.result->data, "CSR2")) return false;
        Reader r{p.result->data, 4}; const auto sequence = r.num(); const auto api = r.num(1); const auto success = r.num(1), eof = r.num(1);
        const auto count = r.num(), actual_hashed = r.num(), actual_position = r.num(); const auto actual_prefix = r.array<32>(); const auto evidence = r.blob(); const auto error = r.str();
        if (!r.done() || sequence != intent.sequence || api != static_cast<uint8_t>(intent.api) || success > 1 || eof > 1 || count > kFileObjectChunk ||
            actual_hashed > kMaxFileTransferBytes || actual_position > kMaxFileTransferBytes || error.size() > 1024 || error.find('\0') != std::string::npos) return false;
        if (!evidence.empty()) {
            Reader n{evidence}; const auto native_sequence = n.num(), handle = n.num(), native_api = n.num(1), offset = n.num(), length = n.num(), pos = n.num();
            const auto requested = n.num(4), transferred = n.num(4), submitted = n.num(1), observed = n.num(1), acknowledged = n.num(1), succeeded = n.num(1);
            const auto identity = n.id(); const auto preparation = n.array<32>(); n.array<32>(); const auto intent_hash = n.array<32>(), result_hash = n.array<32>();
            const auto original = std::find_if(native.begin(), native.end(), [&](const auto& p) { return p.intent->effect_sequence == native_sequence; });
            FileObjectIntent original_intent; FileObjectResult original_result;
            const bool file_call = intent.api == FileSourceApi::Read || intent.api == FileSourceApi::HashChunk || intent.api == FileSourceApi::Seek;
            const auto expected_api = intent.api == FileSourceApi::Seek ? FileObjectApi::Seek : FileObjectApi::Read;
            if (!n.done() || original == native.end() || !::chast::intent(original->intent->data, original_intent) || handle == 0 ||
                preparation != digest(file.resource().prepared) || intent_hash != digest(original->intent->data) || native_api != static_cast<uint8_t>(original_intent.api) ||
                (intent.api != FileSourceApi::Bind && (!file_call || original_intent.api != expected_api || native_sequence != intent.native_sequence || handle != intent.handle ||
                    offset != intent.offset || requested != intent.requested || original_intent.handle != handle ||
                    original_intent.offset != offset || original_intent.requested != requested)) ||
                requested > kFileObjectChunk || transferred > requested || submitted > 1 || observed > 1 || acknowledged > 1 || succeeded > 1 ||
                pos != actual_position || length > INT64_MAX) return false;
            if (observed) {
                if (original->result) {
                    if (result_hash != digest(original->result->data) || !::chast::result(original->result->data, original_result) ||
                        handle != original_result.handle || (original_intent.api == FileObjectApi::QueryIdentity && identity != original_result.identity)) return false;
                    if (intent.api != FileSourceApi::Bind) {
                        // Match the original native position change even when
                        // cancellation/digest failure withheld logical output.
                        auto expected_position = position;
                        if (original_result.values[0]) expected_position = original_intent.api == FileObjectApi::Seek ?
                            original_result.position : original_intent.offset + original_result.transferred;
                        if (transferred != original_result.transferred || transferred > original_intent.requested || pos != expected_position ||
                            (original_intent.api == FileObjectApi::Seek && original_result.values[0] && pos != original_intent.offset)) return false;
                    }
                } else if (success || acknowledged || !submitted || result_hash == digest({}) || handle != original_intent.handle) return false;
            } else if (original->result || result_hash != digest({}) || pos != position) return false;
            if (success && (!submitted || !observed || !acknowledged || !succeeded)) return false;
        } else if (success && (intent.api == FileSourceApi::Bind || intent.api == FileSourceApi::Read || intent.api == FileSourceApi::HashChunk || intent.api == FileSourceApi::Seek)) return false;
        if (!success) {
            // A failed logical call can still have observed a native Read or
            // Seek. Retain that position for Release without advancing the
            // hash or treating failed/unknown original effects as successful.
            if (count || eof || actual_hashed != hashed || actual_prefix != prefix || (evidence.empty() && actual_position != position)) return false;
            position = actual_position;
            continue;
        }
        switch (intent.api) {
        case FileSourceApi::Bind: if (bound || started || position || actual_position || actual_hashed) return false; bound = true; break;
        case FileSourceApi::HashStart: if (!bound || started || actual_hashed || actual_position) return false; started = true; break;
        case FileSourceApi::HashChunk: if (!started || finished || intent.offset != position || actual_hashed != hashed + count || actual_position != position + count || bool(eof) != (count == 0)) return false; break;
        case FileSourceApi::HashFinish: if (!started || finished || actual_hashed != hashed || actual_prefix != prefix) return false; finished = true; break;
        case FileSourceApi::Read: if (!finished || intent.offset != position || actual_position != position + count || actual_hashed != hashed || actual_prefix != prefix) return false; break;
        case FileSourceApi::Seek: if (actual_position != intent.offset || actual_hashed != hashed || actual_prefix != prefix) return false; break;
        case FileSourceApi::Release: if (actual_hashed != hashed || actual_position != position || actual_prefix != prefix) return false; break;
        }
        hashed = actual_hashed; position = actual_position; prefix = actual_prefix;
    }
    histories = {logical, token, access_scope_history, restore, barrier}; return true;
}
}
struct ControlCleanupFileHistory::Impl {
    std::shared_ptr<const ControlCleanupRecoveryLineage> lineage;
    std::shared_ptr<const ControlCleanupResourceHistory> original;
    FileObjectPreparation preparation;
    std::vector<DirectoryIdentity> parents;
    NativeFileFacts facts;
    std::vector<std::shared_ptr<const ControlCleanupResourceHistory>> sources;
    bool directory = false;
    std::vector<DirectoryChildRef> children;
    Bytes proof;
};
ControlCleanupFileHistory::ControlCleanupFileHistory(std::shared_ptr<const Impl> p) : impl_(std::move(p)) {}
std::shared_ptr<const ControlCleanupFileHistory> ControlCleanupFileHistory::read(
    std::shared_ptr<const ControlCleanupRecoveryLineage> lineage, const std::string& session, uint64_t resource, std::string* error) {
    if (error) error->clear();
    auto reject = [&](const char* why) -> std::shared_ptr<const ControlCleanupFileHistory> { fail(error, why); return {}; };
    if (!lineage || std::none_of(lineage->sessions().begin(), lineage->sessions().end(), [&](const auto* s) { return s->context.session_id == session; }))
        return reject("native file source is not part of the complete original transaction");
    auto p = std::make_shared<Impl>(); p->lineage = std::move(lineage);
    p->original = p->lineage->source()->resource_history(session, resource, error); if (!p->original) return {};
    const auto& h = *p->original;
    if (!native_preparation(h, p->preparation) || p->preparation.process != DirectoryProcess{h.context().process_id, h.context().os_session_id,
            h.context().process_created, h.context().store.owner_sid} || (p->preparation.borrowed_parent && p->preparation.borrowed_parent->child.resource != resource))
        return reject("native file preparation/context is not canonical or names another original resource");
    if (tagged(h.resource().prepared, "CFO7") || tagged(h.resource().prepared, "CFO8")) {
        const auto claim = p->lineage->source()->resource_history(session, 64, error); Reader wrap{h.resource().prepared, 4};
        wrap.blob(4); const auto owner_hash = wrap.array<32>();
        if (!claim || owner_hash != digest(claim->resource().prepared)) return reject("native file wrapper belongs to another exact source claim");
    }
    const std::shared_ptr<ControlCleanupJournal> unused;
    Lineage tree{unused, h, {}, {}, p->lineage->source(), h.resource().kind};
    if (p->preparation.cleanup_barrier && !tree.member(*p->preparation.cleanup_barrier, resource, p->preparation.object_id, 2, prepared_at(h)))
        return reject("native file lacks its separately acknowledged original lifetime member");
    if (p->preparation.borrowed_parent) {
        if (!p->preparation.cleanup_barrier || !tree.parent(*p->preparation.borrowed_parent, *p->preparation.cleanup_barrier, prepared_at(h)))
            return reject("native file parent/borrow/lifetime lineage is incomplete");
        std::function<bool(const DirectoryBorrowBinding&, unsigned)> parents = [&](const auto& b, unsigned depth) {
            if (depth >= 64) return false;
            const auto directory = tree.get(b.parent_resource); DirectoryPreparation prep;
            if (!directory || !directory_preparation(directory->resource().prepared, prep, h.resource().kind)) return false;
            if (prep.borrowed_parent) { if (!parents(*prep.borrowed_parent, depth + 1)) return false; }
            else for (const auto& a : prep.anchors) p->parents.push_back(a.identity);
            p->parents.push_back(b.root.identity); return true;
        };
        if (!parents(*p->preparation.borrowed_parent, 0)) return reject("native file has no complete original parent identity chain");
    } else for (const auto& a : p->preparation.anchors) p->parents.push_back(a.identity);
    if (p->parents.empty() || p->parents.size() > 64 || !native_file_facts(h, p->preparation, p->facts))
        return reject("native file has ambiguous original handles/results or parent identities");
    if (!source_dependencies(tree, h, p->preparation, p->sources))
        return reject("original source reader/token/scope/restoration/lifetime histories are inconsistent");
    p->facts.names.insert(p->facts.names.begin(), p->preparation.leaf);
    // All relevant recovery aliases are inspected even when their old offer
    // binding cannot authorize a resumed checkpoint (for example CRQ2).
    for (const auto* owner : p->lineage->sessions()) for (const auto& r : owner->resources) {
        if (owner->context.session_id == session && r.id == resource) continue;
        if (!tagged(r.prepared, "CFO7") && !tagged(r.prepared, "CFO8")) continue;
        const auto alias = p->lineage->source()->resource_history(owner->context.session_id, r.id, error); FileObjectPreparation prep;
        if (!alias || !native_preparation(*alias, prep)) return reject("recovery alias has no canonical original file preparation");
        const auto claim = p->lineage->source()->resource_history(owner->context.session_id, 64, error);
        Reader wrap{r.prepared, 4}; wrap.blob(4); const auto claim_hash = wrap.array<32>(); wrap.num(1);
        if (!claim || claim_hash != digest(claim->resource().prepared) || prep.process != DirectoryProcess{owner->context.process_id, owner->context.os_session_id,
                owner->context.process_created, owner->context.store.owner_sid}) return reject("recovery native alias has another source claim/process");
        if (prep.parent != p->preparation.parent) continue;
        NativeFileFacts facts; if (!native_file_facts(*alias, prep, facts)) return reject("recovery alias has invalid actual native call pairing");
        if (p->facts.known && facts.known && facts.id.same_object(p->facts.id)) {
            if (!prep.anchors.back().identity.same_object(p->parents.back())) return reject("same file recovery alias changed its original parent identity");
            p->facts.publication |= facts.publication; p->facts.unknown |= facts.unknown;
            p->facts.names.insert(p->facts.names.end(), facts.names.begin(), facts.names.end());
        }
    }
    std::vector<std::wstring> unique;
    for (const auto& name : p->facts.names) if (std::none_of(unique.begin(), unique.end(), [&](const auto& prior) { return _wcsicmp(name.c_str(), prior.c_str()) == 0; })) unique.push_back(name);
    p->facts.names = std::move(unique);
    p->proof = {'C','F','H','1'}; hash(p->proof, p->lineage->evidence()); text(p->proof, session); number(p->proof, resource);
    hash(p->proof, h.resource().prepared); number(p->proof, p->facts.known, 1); ::chast::identity(p->proof, p->facts.id);
    number(p->proof, p->facts.unknown, 1); number(p->proof, p->facts.publication, 1); number(p->proof, p->parents.size());
    for (const auto& parent : p->parents) ::chast::identity(p->proof, parent);
    // Names remain in the sealed source; the compact proof commits to the
    // entire list without dropping names to fit a durable frame.
    Bytes names; number(names, p->facts.names.size());
    for (const auto& name : p->facts.names) { number(names, name.size(), 2); for (auto c : name) number(names, c, 2); }
    hash(p->proof, names);
    if (!p->sources.empty()) { p->proof[3] = '2'; number(p->proof, p->sources.size()); for (const auto& source : p->sources) { number(p->proof, source->resource_id()); hash(p->proof, source->resource().prepared); } }
    return std::shared_ptr<const ControlCleanupFileHistory>(new const ControlCleanupFileHistory(std::move(p)));
}
std::shared_ptr<const ControlCleanupFileHistory> ControlCleanupFileHistory::read_directory(
    std::shared_ptr<const ControlCleanupRecoveryLineage> lineage, const std::string& session, uint64_t resource, std::string* error) {
    if (error) error->clear();
    auto reject = [&](const char* why) -> std::shared_ptr<const ControlCleanupFileHistory> { fail(error, why); return {}; };
    if (!lineage || std::none_of(lineage->sessions().begin(), lineage->sessions().end(), [&](const auto* s) { return s->context.session_id == session; }))
        return reject("directory is outside the complete original source transaction");
    auto p = std::make_shared<Impl>(); p->lineage = std::move(lineage); p->directory = true;
    p->original = p->lineage->source()->resource_history(session, resource, error); if (!p->original) return {};
    const auto& h = *p->original; DirectoryPreparation prep;
    if (!directory_preparation(h.resource().prepared, prep, h.resource().kind) || prep.process != DirectoryProcess{h.context().process_id,
        h.context().os_session_id, h.context().process_created, h.context().store.owner_sid}) return reject("directory has a foreign original preparation/process");
    const std::shared_ptr<ControlCleanupJournal> unused; Lineage tree{unused, h, {}, {}, p->lineage->source(), h.resource().kind};
    if (prep.cleanup_barrier && !tree.member(*prep.cleanup_barrier, resource, prep.object_id, 1, prepared_at(h)))
        return reject("directory has no acknowledged original lifetime member");
    if (prep.borrowed_parent && (!prep.cleanup_barrier || !tree.parent(*prep.borrowed_parent, *prep.cleanup_barrier, prepared_at(h))))
        return reject("directory has an incomplete original parent borrow/lifetime chain");
    std::function<bool(const DirectoryPreparation&, unsigned)> parents = [&](const auto& origin, unsigned depth) {
        if (depth >= 64) return false;
        if (!origin.borrowed_parent) { for (const auto& a : origin.anchors) p->parents.push_back(a.identity); return true; }
        const auto prior = tree.get(origin.borrowed_parent->parent_resource); DirectoryPreparation parent;
        if (!prior || !directory_preparation(prior->resource().prepared, parent, h.resource().kind) || !parents(parent, depth + 1)) return false;
        p->parents.push_back(origin.borrowed_parent->root.identity); return true;
    };
    if (!parents(prep, 0) || p->parents.empty() || p->parents.size() > 64) return reject("directory lacks its complete original parent identities");
    p->preparation.object_id = prep.object_id; p->preparation.process = prep.process; p->preparation.mode = FileObjectMode::Temporary;
    p->preparation.parent = prep.parent; p->preparation.leaf = prep.leaf;
    p->preparation.cleanup_barrier = prep.cleanup_barrier; p->facts.names.push_back(prep.leaf);
    std::vector<Pair> calls; if (!pairs(h, calls)) return reject("directory has inconsistent original call pairing");
    uint64_t root = 0; const auto parent_handle = prep.borrowed_parent ? prep.borrowed_parent->root.handle : prep.anchors.back().handle;
    for (const auto& call : calls) {
        DirectoryIntent i; DirectoryResult r;
        if (!directory_intent(call.intent->data, i) || i.object_id != prep.object_id || i.sequence != call.intent->effect_sequence)
            return reject("directory intent has another original owner");
        if (call.not_submitted) continue;
        if (!call.result) { p->facts.unknown = true; continue; }
        if (!directory_result(call.result->data, r) || r.api != i.api || r.sequence != i.sequence)
            return reject("directory original return changed its API identity");
        if (i.api == DirectoryApi::Create) {
            if (root || i.handle != parent_handle) return reject("directory create reused an original root");
            if (nt_ok(r.values[0]) && nt_ok(r.io_status)) {
                if (r.information != 2 || !r.handle || r.handle == parent_handle) return reject("directory create lacks its actual new root");
                root = r.handle;
            } else if (r.handle) return reject("directory creation has an ambiguous original handle");
        } else if (i.api == DirectoryApi::QueryIdentity) {
            if (!root || i.handle != root || r.handle != root) return reject("directory identity query has another original root");
            if (r.values[0] && r.values[1]) {
                if (!r.identity.created || r.identity.file_id == std::array<uint8_t, 16>{} || !(r.identity.attributes & 0x10) ||
                    (r.identity.attributes & 0x400) || (p->facts.known && !p->facts.id.same_object(r.identity))) return reject("directory identity changed");
                p->facts.id = r.identity; p->facts.known = true;
            }
        } else if (i.api == DirectoryApi::CloseRoot && r.values[0]) root = 0;
    }
    p->facts.unknown |= h.resource().effect_pending;
    for (const auto* owner : p->lineage->sessions()) if (owner->context == h.context()) for (const auto& child : owner->resources) {
        if (!tagged(child.prepared, "CLP1")) continue;
        Reader wrapper{child.prepared, 4}; DirectoryBorrowBinding b;
        if (!borrow(wrapper.blob(), b) || !wrapper.done()) return reject("directory child has a noncanonical original borrow");
        if (b.parent_resource != resource) continue;
        if (b.parent_object != prep.object_id || b.process != prep.process || (p->facts.known && !b.root.identity.same_object(p->facts.id)) ||
            std::any_of(p->children.begin(), p->children.end(), [&](const auto& prior) { return prior.resource == b.child.resource || prior.object == b.child.object; }))
            return reject("directory child replaced its original parent or sibling identity");
        p->children.push_back(b.child);
    }
    p->proof = {'C','D','H','1'}; hash(p->proof, p->lineage->evidence()); text(p->proof, session); number(p->proof, resource);
    hash(p->proof, h.resource().prepared); number(p->proof, p->facts.known, 1); number(p->proof, p->facts.unknown, 1); ::chast::identity(p->proof, p->facts.id);
    Bytes parents_and_children; for (const auto& parent : p->parents) ::chast::identity(parents_and_children, parent);
    for (const auto& child : p->children) { number(parents_and_children, child.resource); text(parents_and_children, child.object); number(parents_and_children, static_cast<uint8_t>(child.kind), 1); }
    hash(p->proof, parents_and_children);
    return std::shared_ptr<const ControlCleanupFileHistory>(new const ControlCleanupFileHistory(std::move(p)));
}
const std::shared_ptr<const ControlCleanupRecoveryLineage>& ControlCleanupFileHistory::lineage() const { return impl_->lineage; }
const ControlCleanupResourceHistory& ControlCleanupFileHistory::original() const { return *impl_->original; }
const FileObjectPreparation& ControlCleanupFileHistory::preparation() const { return impl_->preparation; }
const std::vector<DirectoryIdentity>& ControlCleanupFileHistory::parent_chain() const { return impl_->parents; }
const FileObjectIdentity& ControlCleanupFileHistory::identity() const { return impl_->facts.id; }
bool ControlCleanupFileHistory::identity_known() const { return impl_->facts.known; }
bool ControlCleanupFileHistory::unknown_effects() const { return impl_->facts.unknown; }
bool ControlCleanupFileHistory::publication_attempted() const { return impl_->facts.publication; }
const std::vector<std::wstring>& ControlCleanupFileHistory::names() const { return impl_->facts.names; }
const std::vector<std::shared_ptr<const ControlCleanupResourceHistory>>& ControlCleanupFileHistory::source_resources() const { return impl_->sources; }
bool ControlCleanupFileHistory::directory() const { return impl_->directory; }
const std::vector<DirectoryChildRef>& ControlCleanupFileHistory::children() const { return impl_->children; }
const Bytes& ControlCleanupFileHistory::evidence() const { return impl_->proof; }
}

namespace chast {
namespace {
ControlCleanupContext recovery_context(Reader& r) {
    ControlCleanupContext c; c.store.host_id = r.str(); c.store.host_fingerprint = r.str(); c.store.owner_sid = r.str();
    c.runtime_id = r.str(); c.session_id = r.str(); c.connection_id = r.num(); c.subject = r.str(); c.revision = r.array<32>();
    c.policy_serial = r.num(); c.os_session_id = static_cast<uint32_t>(r.num(4)); c.process_id = static_cast<uint32_t>(r.num(4)); c.process_created = r.num(); return c;
}
bool authority_binding(const Bytes& b, const Bytes& ticket, const ControlCleanupContext& owner,
    const ControlCleanupReceiveHistory& original, const Bytes& renewed, const Digest* exit = nullptr,
    const ControlCleanupReceiveResumeHistory* resumed = nullptr, const Bytes* source_proof = nullptr, const Digest* original_exit = nullptr) {
    if ((!tagged(b, "CRV1") && !tagged(b, "CRV2")) || ticket.size() <= kTicketSignatureSize || ticket.size() > kTicketMaxSigned) return false;
    Reader r{b, 4}; const auto actual = recovery_context(r), old = recovery_context(r);
    const auto offer = r.array<32>(), checkpoint = r.array<32>(), departed = r.array<32>(), signed_hash = r.array<32>();
    const auto id = r.str(), key = r.str(); const auto expires = r.num(); const auto permissions = r.num(4);
    bool linked = !resumed;
    if (b[3] == '2') {
        const auto prior = recovery_context(r); const auto proof = r.array<32>(), departed_original = r.array<32>();
        const auto ordinal = r.num(), offset = r.num(); const auto prefix = r.array<32>();
        linked = resumed && source_proof && prior == resumed->context() && proof == digest(*source_proof) &&
            (!original_exit || departed_original == *original_exit) && ordinal == resumed->checkpoint().ordinal && offset == resumed->checkpoint().offset && prefix == resumed->checkpoint().prefix_digest;
    }
    AccessTicket t; const Bytes envelope(ticket.begin(), ticket.end() - kTicketSignatureSize);
    return r.done() && linked && actual == owner && old == original.context() && offer == digest(renewed) && checkpoint == digest(original.evidence()) &&
        (!exit || departed == *exit) && signed_hash == digest(ticket) && decode_access_ticket(envelope, &t) == TicketError::None &&
        t.id == id && t.key_id == key && expires == static_cast<uint64_t>(t.expires_at) && t.subject == owner.subject &&
        t.host_id == owner.store.host_id && fingerprint_matches(t.host_public_key_fingerprint, owner.store.host_fingerprint) && t.control_role_revision == owner.revision &&
        (permissions & t.permissions & (kPermissionFileTransfer | kPermissionClipboard)) == (kPermissionFileTransfer | kPermissionClipboard);
}
const ControlCleanupRecord* claim_record(const ControlCleanupResourceHistory& h, Kind kind) {
    const ControlCleanupRecord* selected = nullptr;
    for (const auto& r : h.records()) if (r.kind == Kind::ReceiveRecoveryClaim || r.kind == Kind::ReceiveResumeClaim || r.kind == Kind::ReceiveRestartClaim) {
        if (r.kind != kind || selected || !r.claim || r.claim->owner != h.context() || r.claim->claim_resource != h.resource_id() ||
            r.claim->expected_sequence == UINT64_MAX || r.sequence != r.claim->expected_sequence + 1 || r.previous != r.claim->expected_head || r.data != h.resource().prepared) return nullptr;
        selected = &r;
    }
    return selected;
}
bool resume_preparation(const ControlCleanupResourceHistory& h, const Bytes& claim, const ControlCleanupReceiveHistory& old,
    bool sidecar, FileObjectPreparation& p) {
    const auto& b = h.resource().prepared; if (!tagged(b, "CFO8")) return false;
    Reader wrap{b, 4}; const auto inner = wrap.blob(4); const auto owner_hash = wrap.array<32>(); const auto metadata = wrap.num(1);
    if (!wrap.done() || owner_hash != digest(claim) || metadata != static_cast<uint8_t>(sidecar) || !tagged(inner, "CFO1")) return false;
    Reader r{inner, 4}; const auto kind = sidecar ? ControlCleanupResourceKind::FileSource : ControlCleanupResourceKind::FileReceive;
    if (r.num() != 16 + static_cast<uint8_t>(kind)) return false;
    p.object_id = r.str(); p.mode = static_cast<FileObjectMode>(r.num(1)); p.process = r.process(); p.parent = r.path(); p.leaf = r.path();
    const auto count = r.num(1); if (!count || count > 64) return false;
    for (size_t n = 0; n < count; ++n) { DirectoryAnchor a; a.handle = r.num(); a.identity = r.id(); p.anchors.push_back(a); }
    Bytes canonical;
    return r.done() && h.resource().kind == kind && encode_control_cleanup_file_preparation(p, kind, canonical, nullptr) && canonical == inner &&
        p.mode == (sidecar ? FileObjectMode::Source : FileObjectMode::Resume) &&
        p.process == DirectoryProcess{h.context().process_id, h.context().os_session_id, h.context().process_created, h.context().store.owner_sid} &&
        p.parent == (sidecar ? old.sidecar_parent() : old.payload_parent()) && p.leaf == (sidecar ? old.sidecar_leaf() : old.payload_leaf()) &&
        p.anchors.back().identity.same_object(sidecar ? old.sidecar_parent_identity() : old.payload_parent_identity());
}
struct ResumeNativeReturn { Pair pair; FileObjectIntent call; FileObjectResult returned; uint64_t position = 0, length = 0; DirectoryIdentity identity; bool truncated = false; };
struct ResumeNativeHistory {
    std::vector<ResumeNativeReturn> returns;
    bool unresolved = false, attempted = false, published = false, name_observed = false;
    uint64_t last_data = 0;
};
// Canonical returns are replayed in the original file's own sequence. A
// missing return stops ordinary data interpretation, but keeps earlier Flush
// candidates and the unresolved observation for independent adjudication.
bool resume_native(const ControlCleanupResourceHistory& h, const FileObjectPreparation& p,
    const ControlCleanupReceiveHistory& old, const FileReceiveCheckpoint& base, bool metadata, ResumeNativeHistory& out) {
    std::vector<Pair> records; if (!pairs(h, records)) return false;
    uint64_t handle = 0, position = 0, length = 0; DirectoryIdentity id;
    bool known = false, truncated = false, data_phase = true;
    uint64_t sequence = 0;
    for (const auto& pair : records) {
        FileObjectIntent i; if (!intent(pair.intent->data, i) || i.sequence != pair.intent->effect_sequence || i.object_id != p.object_id ||
            i.sequence != ++sequence || (pair.intent->kind != Kind::NotSubmitted && i.cleanup != (pair.intent->kind == Kind::CleanupIntent))) return false;
        if (!metadata && i.api == FileObjectApi::Publish) out.attempted = true;
        if (!pair.result) { out.unresolved = out.unresolved || !pair.not_submitted; data_phase = false; continue; }
        FileObjectResult r; if (!result(pair.result->data, r) || r.sequence != i.sequence || r.api != i.api ||
            (i.api != FileObjectApi::Open && i.api != FileObjectApi::Probe && i.handle != r.handle)) return false;
        if (i.cleanup) {
            if (i.api != FileObjectApi::Close && i.api != FileObjectApi::CloseAnchor && i.api != FileObjectApi::QueryName && i.api != FileObjectApi::QueryIdentity &&
                i.api != FileObjectApi::Probe && i.api != FileObjectApi::CloseProbe) return false;
            if (!metadata && i.api == FileObjectApi::QueryName && r.values[0] && r.values[0] < kFileObjectNameCapacity &&
                file_object_name_disposition(p, old.checkpoint().binding.offer.final_leaf, r.name) == FileObjectNameDisposition::Published) out.published = out.name_observed = true;
            continue;
        }
        if (!data_phase) continue;
        if (i.api == FileObjectApi::Open) {
            if (i.sequence != 1 || i.handle != p.anchors.back().handle || handle) return false;
            if (!nt_ok(r.values[0]) || !nt_ok(r.io_status) || r.information != 1 || !r.handle || r.handle == UINT64_MAX ||
                std::any_of(p.anchors.begin(), p.anchors.end(), [&](const auto& a) { return a.handle == r.handle; })) { data_phase = false; continue; }
            handle = r.handle;
        } else {
            if (!handle || i.handle != handle) return false;
            if (i.api == FileObjectApi::QueryIdentity) {
                if (!r.values[0] || !r.values[1] || !r.values[2]) { data_phase = false; continue; }
                if (!plain(r.identity) || !r.identity.same_object(metadata ? old.sidecar_identity() : old.payload_identity()) || r.length > INT64_MAX) return false;
                id = r.identity; length = r.length; known = true;
            } else if (i.api == FileObjectApi::Read || i.api == FileObjectApi::Write) {
                if (!known || i.offset != position || r.transferred > i.requested || position > uint64_t(INT64_MAX) - r.transferred ||
                    (metadata && i.api != FileObjectApi::Read) || (!metadata && (i.api == FileObjectApi::Write) != truncated)) return false;
                if (!r.values[0] || (i.api == FileObjectApi::Read && !r.values[1]) || r.transferred != i.requested) { data_phase = false; continue; }
                if (i.api == FileObjectApi::Write && (position > old.checkpoint().binding.offer.size || i.requested > old.checkpoint().binding.offer.size - position)) return false;
                position += r.transferred;
                if (!metadata) out.last_data = pair.result->sequence;
            } else if (i.api == FileObjectApi::Truncate) {
                if (metadata || !known || truncated || i.offset != position || position != base.offset) return false;
                if (!r.values[0] || !r.values[1] || r.length != i.offset) { data_phase = false; continue; }
                truncated = true; length = r.length;
            } else if (i.api == FileObjectApi::Flush) {
                if (metadata || !known || !truncated) return false;
                if (!r.values[0]) { data_phase = false; continue; }
            } else if (i.api == FileObjectApi::Publish) {
                if (metadata || !known || !truncated || position != old.checkpoint().binding.offer.size || i.replace || i.leaf != old.checkpoint().binding.offer.final_leaf) return false;
                out.published = nt_ok(r.values[0]) && nt_ok(r.io_status); data_phase = false;
            } else return false;
        }
        out.returns.push_back({pair, i, r, position, length, id, truncated});
    }
    out.unresolved = out.unresolved || h.resource().effect_pending; return true;
}
const ResumeNativeReturn* native_before(const ResumeNativeHistory& h, uint64_t global) {
    const auto found = std::lower_bound(h.returns.begin(), h.returns.end(), global,
        [](const auto& r, uint64_t value) { return r.pair.result->sequence < value; });
    return found == h.returns.begin() ? nullptr : &*std::prev(found);
}
Bytes resumed_flush(const ResumeNativeReturn& r, const ControlCleanupResourceHistory& h, const Bytes& claim) {
    Bytes b{'C','R','W','1'}; hash(b, claim); hash(b, h.resource().prepared); hash(b, r.pair.intent->data); hash(b, r.pair.result->data);
    number(b, r.call.sequence); number(b, r.position); identity(b, r.identity); return b;
}
Bytes resumed_rename(const ResumeNativeReturn& r, const ControlCleanupResourceHistory& h, const Bytes& claim) {
    Bytes b{'C','R','N','1'}; hash(b, claim); hash(b, h.resource().prepared); hash(b, r.pair.intent->data); hash(b, r.pair.result->data);
    number(b, r.call.sequence); identity(b, r.identity); number(b, r.call.leaf.size(), 2); for (auto c : r.call.leaf) number(b, c, 2); return b;
}
bool predecessor_proof(const ControlCleanupResourceHistory& h, const ControlCleanupRecord& resume,
    const ControlCleanupReceiveHistory& old, const Bytes& renewed, const Bytes& verified, const Bytes& terminal,
    const ControlCleanupReceiveResumeHistory* source, const Bytes& source_proof, const Bytes& source_preparation,
    const Bytes& current_authority, const Bytes& current_ticket) {
    const auto prior = claim_record(h, source ? Kind::ReceiveRestartClaim : Kind::ReceiveRecoveryClaim);
    if (!prior || !h.session_ended() || h.resource().disposition != ControlCleanupDisposition::Verified ||
        h.resource().retirement_evidence != terminal || prior->claim->original_session != old.context().session_id || prior->resource != old.checkpoint().binding.resource ||
        prior->claim->original_file != old.checkpoint().binding.file_resource || prior->claim->original_sidecar != old.sidecar_resource() || prior->sequence >= resume.sequence || !tagged(prior->data, source ? "CRQ4" : "CRQ1")) return false;
    Reader q{prior->data, 4}; const auto authority = q.blob(4), checkpoint = q.blob(4), ticket = q.blob(4), exited = q.blob(4);
    Bytes original_exited;
    if (source) {
        original_exited = q.blob(4); const auto proof = q.blob(4), binding = q.blob(4);
        if (prior->claim->predecessor != source->context().session_id || prior->claim->predecessor_preparation != source_preparation ||
            proof != source_proof || binding != renewed) return false;
    }
    const auto exit_hash = digest(exited);
    const auto original_exit_hash = digest(original_exited);
    if (!q.done() || checkpoint != old.evidence() ||
        !authority_binding(authority, ticket, h.context(), old, renewed, &exit_hash, source, &source_proof, source ? &original_exit_hash : nullptr) ||
        !authority_binding(current_authority, current_ticket, resume.claim->owner, old, renewed, &exit_hash, source, &source_proof, source ? &original_exit_hash : nullptr) ||
        !tagged(verified, source ? "CRF4" : "CRF1")) return false;
    Reader f{verified, 4}; const auto claim_hash = f.array<32>(), checkpoint_hash = f.array<32>(), sidecar_hash = f.array<32>();
    if (source && f.array<32>() != digest(source_proof)) return false;
    const auto body_id = f.id(), sidecar_id = f.id(); const auto length = f.num(), offset = f.num(); const auto prefix = f.array<32>();
    if (!f.done() || claim_hash != digest(prior->data) || checkpoint_hash != digest(old.evidence()) || sidecar_hash != digest(old.sidecar_bytes()) ||
        body_id != old.payload_identity() || sidecar_id != old.sidecar_identity() || length < (source ? source->checkpoint().offset : old.checkpoint().offset) || length > old.checkpoint().binding.offer.size ||
        offset != (source ? source->checkpoint().offset : old.checkpoint().offset) || prefix != (source ? source->checkpoint().prefix_digest : old.checkpoint().prefix_digest)) return false;
    std::vector<Pair> pairs_; if (!pairs(h, pairs_)) return false;
    const Pair* confirmation = nullptr;
    for (const auto& p : pairs_) if (tagged(p.intent->data, "CRS1")) { if (confirmation) return false; confirmation = &p; }
    Bytes intent{'C','R','S','1'}; hash(intent, verified); Bytes returned{'C','R','T','1'}; hash(returned, intent); hash(returned, verified);
    if (!confirmation || !confirmation->result || confirmation->intent->data != intent || confirmation->result->data != returned || confirmation->result->sequence >= resume.sequence) return false;
    Bytes expected{'C','R','E',static_cast<uint8_t>(source ? '4' : '1'),1}; hash(expected, prior->data); hash(expected, verified); number(expected, 65); number(expected, 66);
    number(expected, confirmation->intent->effect_sequence + 1); return expected == terminal;
}
} // namespace
struct ControlCleanupReceiveResumeHistory::Impl {
    std::shared_ptr<const ControlCleanupReceiveResumeHistory> source;
    std::shared_ptr<const ControlCleanupReceiveHistory> original;
    std::shared_ptr<const ControlCleanupResourceHistory> logical, body, sidecar, predecessor;
    FileObjectPreparation body_preparation, sidecar_preparation;
    FileReceiveBinding renewed;
    FileReceiveResumeCheckpoint checkpoint;
    uint64_t count = 0, base_ordinal = 0;
    bool unresolved = false, suffix = false, final_digest = false, attempted = false, native_published = false, published = false;
    Bytes proof;
};
ControlCleanupReceiveResumeHistory::ControlCleanupReceiveResumeHistory(std::shared_ptr<const Impl> p) : impl_(std::move(p)) {}
std::shared_ptr<const ControlCleanupReceiveResumeHistory> ControlCleanupReceiveResumeHistory::read(
    const std::shared_ptr<ControlCleanupJournal>& journal, const std::string& session, uint64_t requested_ordinal, std::string* error) {
    if (error) error->clear();
    if (!journal || !nonce(session)) { fail(error, "resumed history requires an exact journal and session"); return {}; }
    // Walk the durable predecessor graph, then build it oldest-first. No
    // recursive parsing or caller-created checkpoint replaces any ancestor.
    std::vector<std::string> lineage; std::set<std::string> seen; auto current = session;
    for (;;) {
        if (!seen.insert(current).second) { fail(error, "resumed predecessor lineage contains a cycle"); return {}; }
        lineage.push_back(current);
        const auto h = journal->resource_history(current, 64, error); if (!h) return {};
        const auto claim = claim_record(*h, Kind::ReceiveResumeClaim); if (!claim) { fail(error, "resumed predecessor lineage lacks its actual claim"); return {}; }
        if (!tagged(claim->data, "CRQ5")) break;
        const auto verifier = journal->resource_history(claim->claim->predecessor, 64, error); if (!verifier) return {};
        const auto prior = claim_record(*verifier, Kind::ReceiveRestartClaim);
        if (!prior || !tagged(prior->data, "CRQ4") || prior->sequence >= claim->sequence || !nonce(prior->claim->predecessor)) { fail(error, "resumed predecessor lineage is unordered or incomplete"); return {}; }
        current = prior->claim->predecessor;
    }
    std::shared_ptr<const ControlCleanupReceiveResumeHistory> source;
    for (auto it = lineage.rbegin(); it != lineage.rend(); ++it) {
        source = read_generation(journal, *it, *it == session ? requested_ordinal : 0, source, error); if (!source) return {};
    }
    return source;
}
std::shared_ptr<const ControlCleanupReceiveResumeHistory> ControlCleanupReceiveResumeHistory::read_generation(
    const std::shared_ptr<ControlCleanupJournal>& journal, const std::string& session, uint64_t requested_ordinal,
    const std::shared_ptr<const ControlCleanupReceiveResumeHistory>& source, std::string* error) {
    if (error) error->clear();
    auto reject = [&](const char* message) -> std::shared_ptr<const ControlCleanupReceiveResumeHistory> { fail(error, message); return {}; };
    if (!journal || !nonce(session)) return reject("resumed checkpoint history needs an exact journal and owner session");
    auto p = std::make_shared<Impl>(); p->source = source; p->logical = journal->resource_history(session, 64, error); if (!p->logical) return {};
    const auto& logical = *p->logical; const auto claim = claim_record(logical, Kind::ReceiveResumeClaim);
    if (!claim || logical.resource().kind != ControlCleanupResourceKind::FileReceive) return reject("resumed history has no exact original claim frame");
    if (!tagged(claim->data, source ? "CRQ5" : "CRQ3")) return reject(tagged(claim->data, "CRQ2") ?
        "historical CRQ2 lacks the complete renewed binding; preserve its fence for independent adjudication" :
        "this resumed claim version requires its complete later-generation lineage reconstruction");
    Reader q{claim->data, 4}; const auto grant = q.blob(4), ticket = q.blob(4), verified = q.blob(4), terminal = q.blob(4), authority = q.blob(4), renewed = q.blob(4);
    const auto source_proof = source ? q.blob(4) : Bytes{};
    if (!q.done() || !binding(renewed, p->renewed) || !tagged(grant, "CRU1") || terminal != claim->claim->predecessor_terminal)
        return reject("resumed claim inputs are incomplete or noncanonical");
    p->original = ControlCleanupReceiveHistory::read(journal, claim->claim->original_session, claim->resource, 0, error); if (!p->original) return {};
    const auto& old = *p->original; auto expected = old.checkpoint().binding; expected.offer = p->renewed.offer;
    if (old.chain_sequence() != logical.sequence() || old.chain_head() != logical.head() || !old.original_data_open() ||
        old.checkpoint().ordinal != old.acknowledged_checkpoints() || p->renewed != expected || p->renewed.offer.generation == old.checkpoint().binding.offer.generation ||
        p->renewed.offer.size != old.checkpoint().binding.offer.size || p->renewed.offer.digest != old.checkpoint().binding.offer.digest ||
        p->renewed.offer.final_leaf != old.checkpoint().binding.offer.final_leaf || claim->claim->original_file != old.checkpoint().binding.file_resource ||
        claim->claim->original_sidecar != old.sidecar_resource() || logical.context().store != old.context().store || logical.context().subject != old.context().subject ||
        !authority_binding(authority, ticket, logical.context(), old, renewed, nullptr, source.get(), &source_proof)) return reject("resumed claim changed the original offer, account, fence or authority binding");
    Reader g{grant, 4}; const auto auth_hash = g.array<32>(), proof_hash = g.array<32>(), terminal_hash = g.array<32>(); const auto sequence = g.num(); const auto head = g.array<32>();
    if (!g.done() || auth_hash != digest(authority) || proof_hash != digest(verified) || terminal_hash != digest(terminal) ||
        sequence != claim->claim->expected_sequence || head != claim->claim->expected_head) return reject("resumed grant differs from its exact sealed inputs and atomic chain point");
    p->predecessor = journal->resource_history(claim->claim->predecessor, 64, error);
    if (source && p->predecessor) {
        const auto prior = claim_record(*p->predecessor, Kind::ReceiveRestartClaim);
        if (!prior || !source->current(*journal) || source->original().context() != old.context() || source->original().evidence() != old.evidence() ||
            source_proof != source->evidence_at(prior->claim->expected_sequence, prior->claim->expected_head)) return reject("later resumed lineage changed its exact historical source checkpoint evidence");
    }
    if (!p->predecessor || p->predecessor->sequence() != logical.sequence() || p->predecessor->head() != logical.head() ||
        !predecessor_proof(*p->predecessor, *claim, old, renewed, verified, terminal, source.get(), source_proof, source ? source->claim_preparation() : Bytes{}, authority, ticket)) return reject("resumed claim lacks its exact independently ended prefix verifier");
    p->body = journal->resource_history(session, 65, error); p->sidecar = journal->resource_history(session, 66, error);
    if (!p->body || !p->sidecar || !same_point(logical, *p->body) || !same_point(logical, *p->sidecar) ||
        !resume_preparation(*p->body, claim->data, old, false, p->body_preparation) || !resume_preparation(*p->sidecar, claim->data, old, true, p->sidecar_preparation))
        return reject("resumed checkpoint lacks its distinct original body/sidecar preparations at one chain point");
    ResumeNativeHistory body, metadata;
    auto base = old.checkpoint(); if (source) { base.offset = source->checkpoint().offset; base.ordinal = source->checkpoint().ordinal; base.prefix_digest = source->checkpoint().prefix_digest; }
    p->base_ordinal = base.ordinal;
    if (!resume_native(*p->body, p->body_preparation, old, base, false, body) || !resume_native(*p->sidecar, p->sidecar_preparation, old, base, true, metadata))
        return reject("resumed native history is not canonical or does not follow its original file state");
    std::vector<Pair> effects; if (!pairs(logical, effects)) return reject("resumed logical effects are not paired");
    bool hash_live = false, prefix_confirmed = false, selected = false; uint64_t offset = 0, ordinal_ = base.ordinal, consumed = 0, last_flush = 0, checkpoint_global = 0;
    Digest snapshot{}; uint64_t snapshot_global = 0; Bytes final_proof, publication_proof;
    for (const auto& pair : effects) {
        const auto& b = pair.intent->data; const auto* native = native_before(body, pair.intent->sequence);
        if (tagged(b, "CRF2")) final_proof = b;
        if (tagged(b, "CRF3")) publication_proof = b;
        if (!pair.result) { p->unresolved = p->unresolved || !pair.not_submitted; continue; }
        if (tagged(b, "CRH2")) {
            Reader call{b, 4}; const auto api = call.num(1), sequence_ = call.num(), at = call.num(), count = call.num(); const auto bytes = call.array<32>(), claim_hash = call.array<32>();
            if (!call.done() || api < 1 || api > 4 || sequence_ != pair.intent->effect_sequence || at != offset || claim_hash != digest(claim->data) ||
                (api == 4) != (pair.intent->kind == Kind::CleanupIntent)) return reject("resumed hash intent changed its sequence, offset, owner or cleanup scope");
            Reader returned{pair.result->data, 0}; if (returned.take(4) != Bytes({'C','R','J','2'}) || returned.num(1) != api) return reject("resumed hash return changed its operation");
            const auto ok = returned.num(1); if (ok > 1 || returned.array<32>() != digest(b)) return reject("resumed hash return changed its original intent");
            Digest result_digest{}; if (api == 3 && ok) result_digest = returned.array<32>();
            if (!returned.done()) return reject("resumed hash return is noncanonical");
            if (!ok) continue;
            if (api == 1) { if (hash_live || count || offset || bytes != digest({})) return reject("resumed hash initialization is out of order"); hash_live = true; }
            else if (api == 2) {
                if (!hash_live || !count || count > kFileObjectChunk || !native || native->pair.result->sequence <= consumed || native->call.offset != offset || native->call.requested != count || native->returned.transferred != count ||
                    (native->call.api != (prefix_confirmed ? FileObjectApi::Write : FileObjectApi::Read)) || bytes != (prefix_confirmed ? native->call.digest : native->returned.digest) ||
                    offset > p->renewed.offer.size || count > p->renewed.offer.size - offset) return reject("resumed hash update lacks the exact unconsumed original Read/Write return");
                offset += count; consumed = native->pair.result->sequence;
            } else if (api == 3) { if (!hash_live || count || bytes != digest({})) return reject("resumed hash snapshot is out of order"); snapshot = result_digest; snapshot_global = pair.result->sequence; }
            else { if (count || bytes != digest({})) return reject("resumed hash clear contains data"); hash_live = false; }
            continue;
        }
        Bytes acknowledgment{'C','R','T','2'}; hash(acknowledgment, b);
        if (pair.intent->kind != Kind::Intent || acknowledgment != pair.result->data) return reject("resumed evidence return does not confirm its original ordinary intent");
        if (tagged(b, "CRP3")) {
            Reader r{b, 4}; const auto claim_hash = r.array<32>(), metadata_hash = r.array<32>(); const auto length = r.num(), at = r.num(); const auto prefix = r.array<32>();
            const auto* sidecar = native_before(metadata, pair.intent->sequence);
            if (!r.done() || prefix_confirmed || claim_hash != digest(claim->data) || metadata_hash != digest(old.sidecar_bytes()) || at != offset || at != base.offset ||
                prefix != base.prefix_digest || snapshot != prefix || !snapshot_global || !native || native->length != length || length < at || length > p->renewed.offer.size ||
                !sidecar || sidecar->call.api != FileObjectApi::Read || sidecar->call.offset || sidecar->returned.transferred != old.sidecar_bytes().size() ||
                sidecar->length != old.sidecar_bytes().size() || sidecar->returned.digest != metadata_hash) return reject("resumed writable prefix proof lacks the actual CRM1/Read/hash chain");
            prefix_confirmed = true;
        } else if (tagged(b, "CRK2") || tagged(b, "CRF2")) {
            Reader r{b, 4}; const auto claim_hash = r.array<32>(); const auto first = r.num(), second = r.num(); const auto flush_hash = r.array<32>(); const auto flush_sequence = r.num(); const auto prefix = r.array<32>();
            const bool final = b[2] == 'F'; const auto at = final ? first : second, ordinal = final ? second : first;
            if (!r.done() || !prefix_confirmed || p->final_digest || claim_hash != digest(claim->data) || at != offset || !hash_live || !snapshot_global || snapshot != prefix ||
                !native || native->call.api != FileObjectApi::Flush || !native->truncated || native->position != at || native->length != at || native->call.sequence != flush_sequence ||
                flush_hash != digest(resumed_flush(*native, *p->body, claim->data)) || native->pair.result->sequence >= snapshot_global ||
                intervening_native_effect(*p->body, native->pair.result->sequence, pair.intent->sequence) ||
                (final ? ordinal != ordinal_ || at != p->renewed.offer.size || prefix != p->renewed.offer.digest : ordinal_ == UINT64_MAX || ordinal != ordinal_ + 1 || flush_sequence <= last_flush))
                return reject("resumed checkpoint/final digest lacks its exact snapshot, original Flush and ordered binding");
            if (final) { p->final_digest = true; final_proof = b; }
            else {
                ++p->count; ordinal_ = ordinal; last_flush = flush_sequence;
                if (!requested_ordinal || requested_ordinal == ordinal_) {
                    p->checkpoint = {p->renewed.offer, session, p->body_preparation.object_id, 64, 65, ordinal_, at, flush_sequence, prefix, b};
                    checkpoint_global = pair.result->sequence; selected = true;
                }
            }
        } else if (tagged(b, "CRF3")) {
            Reader r{b, 4}; const auto claim_hash = r.array<32>(), final_hash = r.array<32>(), rename_hash = r.array<32>();
            if (!r.done() || p->published || !p->final_digest || claim_hash != digest(claim->data) || final_hash != digest(final_proof) || !native ||
                native->call.api != FileObjectApi::Publish || !nt_ok(native->returned.values[0]) || !nt_ok(native->returned.io_status) ||
                rename_hash != digest(resumed_rename(*native, *p->body, claim->data)) || intervening_native_effect(*p->body, native->pair.result->sequence, pair.intent->sequence))
                return reject("resumed publication confirmation lacks the exact complete digest and original Rename return");
            p->published = true; publication_proof = b;
        } else return reject("unknown resumed logical confirmation format");
    }
    if (!selected) return reject("requested resumed checkpoint has no durable acknowledgment");
    p->unresolved = p->unresolved || logical.resource().effect_pending || body.unresolved || metadata.unresolved;
    p->suffix = body.last_data > checkpoint_global; p->attempted = body.attempted; p->native_published = body.published;
    if (!logical.resource().retirement_evidence.empty()) {
        const auto& terminal_ = logical.resource().retirement_evidence; Reader r{terminal_, 4};
        if (!tagged(terminal_, "CRE3")) return reject("resumed participant has an unknown terminal proof");
        const auto full = r.num(1), attempted = r.num(1), published = r.num(1), native = r.num(1), observed = r.num(1);
        const auto claim_hash = r.array<32>(), final_hash = r.array<32>(), publication_hash = r.array<32>(); const auto at = r.num(), ordinal = r.num(), sequence_ = r.num();
        if (!r.done() || full > 1 || published > 1 || native > 1 || observed > 1 ||
            (full && !p->final_digest) || (published && !p->published) || native != static_cast<uint64_t>(body.published) || observed != static_cast<uint64_t>(body.name_observed) || attempted > 1 ||
            (body.attempted && !attempted) || claim_hash != digest(claim->data) || final_hash != digest(final_proof) || publication_hash != digest(publication_proof) ||
            at != offset || ordinal != ordinal_ || sequence_ != logical.resource().effect_sequence) return reject("resumed participant terminal proof conflicts with its actual confirmed history");
        p->attempted = attempted != 0;
    }
    if (!old.current(*journal) || !journal->history_current(logical) || !journal->history_current(*p->body) || !journal->history_current(*p->sidecar) || !journal->history_current(*p->predecessor))
        return reject("resumed checkpoint reconstruction advanced; reread at one complete chain point");
    p->proof = {'C','R','L','1'}; hash(p->proof, old.evidence()); hash(p->proof, claim->data); hash(p->proof, p->checkpoint.evidence);
    number(p->proof, logical.sequence()); p->proof.insert(p->proof.end(), logical.head().begin(), logical.head().end());
    number(p->proof, p->count); number(p->proof, p->unresolved, 1); number(p->proof, p->suffix, 1); number(p->proof, p->final_digest, 1);
    number(p->proof, p->attempted, 1); number(p->proof, p->native_published, 1); number(p->proof, p->published, 1);
    return std::shared_ptr<const ControlCleanupReceiveResumeHistory>(new const ControlCleanupReceiveResumeHistory(std::move(p)));
}
const ControlCleanupContext& ControlCleanupReceiveResumeHistory::context() const { return impl_->logical->context(); }
const ControlCleanupReceiveHistory& ControlCleanupReceiveResumeHistory::original() const { return *impl_->original; }
const std::shared_ptr<const ControlCleanupReceiveHistory>& ControlCleanupReceiveResumeHistory::original_history() const { return impl_->original; }
const FileReceiveOfferBinding& ControlCleanupReceiveResumeHistory::offer() const { return impl_->renewed.offer; }
const FileReceiveResumeCheckpoint& ControlCleanupReceiveResumeHistory::checkpoint() const { return impl_->checkpoint; }
uint64_t ControlCleanupReceiveResumeHistory::acknowledged_checkpoints() const { return impl_->count; }
bool ControlCleanupReceiveResumeHistory::unresolved_effects() const { return impl_->unresolved; }
bool ControlCleanupReceiveResumeHistory::suffix_observed() const { return impl_->suffix; }
bool ControlCleanupReceiveResumeHistory::final_digest_observed() const { return impl_->final_digest; }
bool ControlCleanupReceiveResumeHistory::publication_attempted() const { return impl_->attempted; }
bool ControlCleanupReceiveResumeHistory::native_publication_observed() const { return impl_->native_published; }
bool ControlCleanupReceiveResumeHistory::publication_confirmed() const { return impl_->published; }
bool ControlCleanupReceiveResumeHistory::participant_ended() const { return impl_->logical->session_ended(); }
uint64_t ControlCleanupReceiveResumeHistory::chain_sequence() const { return impl_->logical->sequence(); }
const Digest& ControlCleanupReceiveResumeHistory::chain_head() const { return impl_->logical->head(); }
bool ControlCleanupReceiveResumeHistory::current(const ControlCleanupJournal& journal) const {
    for (auto h = this; h; h = h->impl_->source.get()) if (!h->impl_->original->current(journal) || !journal.history_current(*h->impl_->logical) || !journal.history_current(*h->impl_->body) ||
        !journal.history_current(*h->impl_->sidecar) || !journal.history_current(*h->impl_->predecessor)) return false;
    return true;
}
const Bytes& ControlCleanupReceiveResumeHistory::evidence() const { return impl_->proof; }
bool ControlCleanupReceiveResumeHistory::available_for_restart() const {
    return impl_->original->recovery_session() == context().session_id && impl_->logical->resource().recovery_session.empty() &&
        impl_->body->resource().recovery_session.empty() && impl_->sidecar->resource().recovery_session.empty() &&
        latest_checkpoint() && !impl_->attempted && !impl_->native_published && !impl_->published;
}
bool ControlCleanupReceiveResumeHistory::latest_checkpoint() const { return impl_->checkpoint.ordinal == impl_->base_ordinal + impl_->count; }
bool ControlCleanupReceiveResumeHistory::preserved_for_claim(const ControlCleanupJournal& journal, const std::string& original_fence, const std::string& participant_fence) const {
    if (!(impl_->original->transferred_for_claim(journal, context().session_id, original_fence) &&
        journal.history_preserved(*impl_->logical, participant_fence) && journal.history_preserved(*impl_->body, participant_fence) &&
        journal.history_preserved(*impl_->sidecar, participant_fence) && journal.history_preserved(*impl_->predecessor, {}))) return false;
    for (auto h = impl_->source.get(); h; h = h->impl_->source.get()) for (const auto* r : {h->impl_->logical.get(), h->impl_->body.get(), h->impl_->sidecar.get(), h->impl_->predecessor.get()}) {
        const auto& fence = r->resource().recovery_session; if (!journal.history_fenced(*r, fence, fence)) return false;
    }
    return true;
}
const Bytes& ControlCleanupReceiveResumeHistory::claim_preparation() const { return impl_->logical->resource().prepared; }
Bytes ControlCleanupReceiveResumeHistory::evidence_at(uint64_t sequence, const Digest& head) const {
    auto b = impl_->proof; if (b.size() < 140) return {};
    for (unsigned n = 0; n < 8; ++n) b[100 + n] = static_cast<uint8_t>(sequence >> (8 * n));
    std::copy(head.begin(), head.end(), b.begin() + 108); return b;
}
} // namespace chast
