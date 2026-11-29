#include "win/display_recovery_identity.h"
#include "chast/security.h"
#include <bcrypt.h>
#include <sddl.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <cstddef>

namespace chast {
namespace recovery_identity_detail {
struct Packed {
    uint32_t magic, version, kind, session_id, boot_id, reserved;
    uint64_t authentication_id;
    char transaction_id[33], owner_sid[256];
    uint8_t padding[7];
};
static_assert(sizeof(Packed) == 328);
bool fail(std::string* error, const char* detail) {
    if (error) *error = detail;
    return false;
}
bool pack(const DisplayRecoveryIdentity& identity, Packed& out) {
    const auto& context = identity.context;
    if ((identity.kind != DisplayRecoveryKind::Topology && identity.kind != DisplayRecoveryKind::PersistentMode) ||
        identity.transaction_id.size() != 32 || !std::all_of(identity.transaction_id.begin(), identity.transaction_id.end(),
            [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }) ||
        !context.has_boot_id || !context.authentication_id || context.owner_sid.empty() || context.owner_sid.size() >= 256 ||
        context.owner_sid.find('\0') != std::string::npos) return false;
    PSID sid = nullptr;
    if (!ConvertStringSidToSidA(context.owner_sid.c_str(), &sid)) return false;
    LPSTR text = nullptr;
    const bool canonical = IsValidSid(sid) && ConvertSidToStringSidA(sid, &text) && context.owner_sid == text;
    if (text) LocalFree(text);
    LocalFree(sid);
    if (!canonical) return false;
    std::memset(&out, 0, sizeof(out));
    out.magic = 0x43524931; out.version = 1; // CRI1 immutable recovery identity.
    out.kind = static_cast<uint32_t>(identity.kind); out.session_id = context.session_id;
    out.boot_id = context.boot_id; out.authentication_id = context.authentication_id;
    std::copy(identity.transaction_id.begin(), identity.transaction_id.end(), out.transaction_id);
    std::copy(context.owner_sid.begin(), context.owner_sid.end(), out.owner_sid);
    return true;
}
bool decode(const std::vector<uint8_t>& bytes, DisplayRecoveryIdentity& identity) {
    if (bytes.size() != sizeof(Packed)) return false;
    Packed stored{};
    std::memcpy(&stored, bytes.data(), sizeof(stored));
    const auto id_end = std::find(std::begin(stored.transaction_id), std::end(stored.transaction_id), '\0');
    const auto sid_end = std::find(std::begin(stored.owner_sid), std::end(stored.owner_sid), '\0');
    if (id_end == std::end(stored.transaction_id) || sid_end == std::end(stored.owner_sid)) return false;
    DisplayRecoveryIdentity candidate;
    candidate.transaction_id.assign(stored.transaction_id, id_end);
    candidate.kind = static_cast<DisplayRecoveryKind>(stored.kind);
    candidate.context = {std::string(stored.owner_sid, sid_end), stored.session_id,
        stored.authentication_id, stored.boot_id, true};
    Packed canonical{};
    if (!pack(candidate, canonical) || std::memcmp(&stored, &canonical, sizeof(stored))) return false;
    identity = std::move(candidate);
    return true;
}
} // namespace recovery_identity_detail

HANDLE create_identified_display_recovery_store(const std::wstring& path,
    DisplayRecoveryKind kind, std::string* error) {
    using namespace recovery_identity_detail;
    if (error) error->clear();
    DisplayRecoveryIdentity identity;
    identity.kind = kind;
    if (!read_display_uninstall_context(identity.context, error)) return INVALID_HANDLE_VALUE;
    std::array<uint8_t, 16> random{};
    if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        fail(error, "cannot generate the display recovery transaction identity"); return INVALID_HANDLE_VALUE;
    }
    constexpr char hex[] = "0123456789abcdef";
    for (auto byte : random) { identity.transaction_id += hex[byte >> 4]; identity.transaction_id += hex[byte & 15]; }
    Packed packed{};
    if (!pack(identity, packed)) {
        fail(error, "display recovery requires a complete canonical boot and login identity"); return INVALID_HANDLE_VALUE;
    }
    HANDLE file = create_display_topology_store(path, error);
    if (file == INVALID_HANDLE_VALUE) return file;
    if (!append_display_topology_record(file, DisplayTopologyRecordKind::Identity, &packed, sizeof(packed), error)) {
        CloseHandle(file); return INVALID_HANDLE_VALUE;
    }
    DisplayUninstallDesktopContext current;
    if (!read_display_uninstall_context(current, error) || current != identity.context) {
        CloseHandle(file);
        fail(error, "display recovery context changed while publishing its identity; preserve pending evidence");
        return INVALID_HANDLE_VALUE;
    }
    return file;
}

bool read_display_recovery_identity(const std::vector<DisplayTopologyRecord>& records,
    DisplayRecoveryKind kind, DisplayRecoveryIdentity& identity, bool& present, std::string* error) {
    using namespace recovery_identity_detail;
    identity = {}; present = false;
    if (error) error->clear();
    if (kind != DisplayRecoveryKind::Topology && kind != DisplayRecoveryKind::PersistentMode)
        return fail(error, "unsupported recovery transaction kind");
    if (records.empty()) return fail(error, "display recovery journal has no complete records");
    const auto count = std::count_if(records.begin(), records.end(), [](const auto& record) {
        return record.kind == DisplayTopologyRecordKind::Identity;
    });
    if (!count) return true;
    DisplayRecoveryIdentity candidate;
    if (count != 1 || records.front().kind != DisplayTopologyRecordKind::Identity || records.front().sequence != 1 ||
        !decode(records.front().payload, candidate) || candidate.kind != kind)
        return fail(error, "display recovery identity is invalid, misplaced or belongs to another transaction kind");
    for (size_t i = 1; i < records.size(); ++i) {
        const auto record_kind = records[i].kind;
        if (records[i].sequence != i + 1 ||
            (record_kind != DisplayTopologyRecordKind::Terminal && (kind == DisplayRecoveryKind::Topology ?
                record_kind != DisplayTopologyRecordKind::Recovery && record_kind != DisplayTopologyRecordKind::Growth :
                record_kind != DisplayTopologyRecordKind::PersistentMode)))
            return fail(error, "display recovery payload conflicts with its immutable transaction identity");
    }
    identity = std::move(candidate); present = true;
    return true;
}

bool validate_display_recovery_context(const std::vector<DisplayTopologyRecord>& records,
    DisplayRecoveryKind kind, std::string* error) {
    DisplayRecoveryIdentity identity;
    bool present = false;
    if (!read_display_recovery_identity(records, kind, identity, present, error)) return false;
    if (!present) return true;
    DisplayUninstallDesktopContext current;
    if (!read_display_uninstall_context(current, error)) return false;
    return current == identity.context || recovery_identity_detail::fail(error,
        "display recovery belongs to a different boot or login; preserve the original transaction");
}

namespace recovery_reference_detail {
struct PackedReference {
    uint32_t magic, version, bytes, reserved;
    recovery_identity_detail::Packed identity;
    uint32_t volume, index_high, index_low, reserved_file;
    uint64_t prefix_bytes, sequence;
    std::array<uint8_t, 32> prefix_sha256, checksum;
};
static_assert(sizeof(PackedReference) == 440 && offsetof(PackedReference, checksum) == 408);
using recovery_identity_detail::fail;
bool pack(const DisplayRecoveryReference& reference, PackedReference& out) {
    std::memset(&out, 0, sizeof(out));
    if (!recovery_identity_detail::pack(reference.identity, out.identity) ||
        (!reference.file_index_high && !reference.file_index_low) || reference.sequence < 2 ||
        reference.prefix_bytes <= sizeof(recovery_identity_detail::Packed) || reference.prefix_bytes > 128ull * 1024 * 1024 ||
        reference.sequence > reference.prefix_bytes / 40 ||
        std::all_of(reference.prefix_sha256.begin(), reference.prefix_sha256.end(), [](auto byte) { return byte == 0; })) return false;
    out.magic = 0x43525231; out.version = 1; out.bytes = sizeof(out); // CRR1 file/prefix reference.
    out.volume = reference.volume; out.index_high = reference.file_index_high; out.index_low = reference.file_index_low;
    out.prefix_bytes = reference.prefix_bytes; out.sequence = reference.sequence; out.prefix_sha256 = reference.prefix_sha256;
    return sha256(reinterpret_cast<const uint8_t*>(&out), offsetof(PackedReference, checksum), out.checksum);
}
bool file_info(HANDLE file, BY_HANDLE_FILE_INFORMATION& info, uint64_t& bytes, std::string* error) {
    LARGE_INTEGER size{};
    if (!GetFileInformationByHandle(file, &info) || info.nNumberOfLinks != 1 ||
        info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT) ||
        (!info.nFileIndexHigh && !info.nFileIndexLow) || !GetFileSizeEx(file, &size) ||
        size.QuadPart <= 0 || size.QuadPart > 128ll * 1024 * 1024)
        return fail(error, "recovery reference requires one bounded regular file with stable file identity");
    bytes = static_cast<uint64_t>(size.QuadPart); return true;
}
bool same_file(const BY_HANDLE_FILE_INFORMATION& a, const BY_HANDLE_FILE_INFORMATION& b) {
    return a.dwVolumeSerialNumber == b.dwVolumeSerialNumber && a.nFileIndexHigh == b.nFileIndexHigh &&
        a.nFileIndexLow == b.nFileIndexLow && a.nNumberOfLinks == b.nNumberOfLinks;
}
bool digest(HANDLE file, uint64_t bytes, std::array<uint8_t, 32>& hash, std::string* error) {
    LARGE_INTEGER zero{}, saved{};
    if (!SetFilePointerEx(file, zero, &saved, FILE_CURRENT) || !SetFilePointerEx(file, zero, nullptr, FILE_BEGIN))
        return fail(error, "cannot seek the recorded recovery prefix");
    Sha256 sha;
    std::array<uint8_t, 65536> buffer{};
    bool ok = sha.ready();
    while (ok && bytes) {
        const DWORD requested = static_cast<DWORD>(std::min<uint64_t>(bytes, buffer.size()));
        DWORD read = 0;
        ok = ReadFile(file, buffer.data(), requested, &read, nullptr) && read == requested && sha.update(buffer.data(), read);
        if (ok) bytes -= read;
    }
    ok = ok && sha.finish(hash);
    const bool restored = SetFilePointerEx(file, saved, nullptr, FILE_BEGIN) != FALSE;
    return (ok && restored) || fail(error, "cannot hash the exact recovery prefix or restore its file position");
}
bool load(HANDLE file, const std::wstring& path, DisplayRecoveryKind kind, std::vector<DisplayTopologyRecord>& records,
    DisplayRecoveryIdentity& identity, BY_HANDLE_FILE_INFORMATION& info, uint64_t& bytes, std::string* error) {
    bool partial = false, present = false;
    if (!validate_display_topology_store_handle(file, path, error) || !file_info(file, info, bytes, error) ||
        !load_display_topology_records(file, records, &partial, error) || partial ||
        !read_display_recovery_identity(records, kind, identity, present, error) || !present ||
        records.size() < 2 || records.back().end_offset != bytes)
        return fail(error, "recovery dependency requires complete identified records, not legacy, torn or identity-only evidence");
    return true;
}
} // namespace recovery_reference_detail

bool encode_display_recovery_reference(const DisplayRecoveryReference& reference,
    std::vector<uint8_t>& bytes, std::string* error) {
    bytes.clear(); if (error) error->clear();
    recovery_reference_detail::PackedReference packed{};
    if (!recovery_reference_detail::pack(reference, packed))
        return recovery_identity_detail::fail(error, "cannot encode an incomplete recovery reference");
    const auto* data = reinterpret_cast<const uint8_t*>(&packed);
    bytes.assign(data, data + sizeof(packed)); return true;
}
bool decode_display_recovery_reference(const std::vector<uint8_t>& bytes,
    DisplayRecoveryReference& reference, std::string* error) {
    reference = {}; if (error) error->clear();
    using namespace recovery_reference_detail;
    if (bytes.size() != sizeof(PackedReference)) return fail(error, "unsupported recovery reference size");
    PackedReference packed{};
    std::memcpy(&packed, bytes.data(), sizeof(packed));
    const auto* data = reinterpret_cast<const uint8_t*>(&packed.identity);
    DisplayRecoveryReference candidate;
    if (!recovery_identity_detail::decode(std::vector<uint8_t>(data, data + sizeof(packed.identity)), candidate.identity))
        return fail(error, "recovery reference has an invalid transaction identity");
    candidate.volume = packed.volume; candidate.file_index_high = packed.index_high; candidate.file_index_low = packed.index_low;
    candidate.prefix_bytes = packed.prefix_bytes; candidate.sequence = packed.sequence; candidate.prefix_sha256 = packed.prefix_sha256;
    PackedReference canonical{};
    if (!pack(candidate, canonical) || std::memcmp(&packed, &canonical, sizeof(packed)))
        return fail(error, "recovery reference is corrupt or noncanonical");
    reference = std::move(candidate); return true;
}
bool capture_display_recovery_reference(HANDLE file, const std::wstring& path, DisplayRecoveryKind kind,
    DisplayRecoveryReference& reference, std::string* error) {
    reference = {}; if (error) error->clear();
    using namespace recovery_reference_detail;
    DisplayRecoveryReference candidate;
    std::vector<DisplayTopologyRecord> records;
    BY_HANDLE_FILE_INFORMATION before{}, after{};
    uint64_t bytes = 0, after_bytes = 0;
    if (!load(file, path, kind, records, candidate.identity, before, bytes, error) ||
        records.back().kind == DisplayTopologyRecordKind::Terminal ||
        !validate_display_recovery_context(records, kind, error))
        return fail(error, "a new recovery dependency requires the original live non-terminal transaction");
    candidate.volume = before.dwVolumeSerialNumber; candidate.file_index_high = before.nFileIndexHigh;
    candidate.file_index_low = before.nFileIndexLow; candidate.prefix_bytes = bytes; candidate.sequence = records.back().sequence;
    if (!digest(file, bytes, candidate.prefix_sha256, error) || !file_info(file, after, after_bytes, error) ||
        bytes != after_bytes || !same_file(before, after) || !validate_display_recovery_context(records, kind, error) ||
        !validate_display_topology_store_handle(file, path, error))
        return fail(error, "recovery file or context changed while binding its prefix");
    reference = std::move(candidate); return true;
}
bool validate_display_recovery_reference(HANDLE file, const std::wstring& path,
    const DisplayRecoveryReference& reference, bool allow_progress, std::string* error) {
    if (error) error->clear();
    using namespace recovery_reference_detail;
    PackedReference canonical{};
    if (!pack(reference, canonical)) return fail(error, "recovery reference is incomplete");
    std::vector<DisplayTopologyRecord> records;
    DisplayRecoveryIdentity identity;
    BY_HANDLE_FILE_INFORMATION before{}, after{};
    uint64_t bytes = 0, after_bytes = 0;
    if (!load(file, path, reference.identity.kind, records, identity, before, bytes, error) || identity != reference.identity ||
        before.dwVolumeSerialNumber != reference.volume || before.nFileIndexHigh != reference.file_index_high ||
        before.nFileIndexLow != reference.file_index_low || records.back().sequence < reference.sequence || bytes < reference.prefix_bytes ||
        (!allow_progress && (records.back().sequence != reference.sequence || bytes != reference.prefix_bytes)))
        return fail(error, "recovery reference no longer names the original file and record history");
    const auto& bound = records[static_cast<size_t>(reference.sequence - 1)];
    if (bound.sequence != reference.sequence || bound.end_offset != reference.prefix_bytes)
        return fail(error, "recovery reference does not end at its recorded validated frame");
    std::array<uint8_t, 32> hash{};
    if (!digest(file, reference.prefix_bytes, hash, error) || hash != reference.prefix_sha256 ||
        !file_info(file, after, after_bytes, error) || bytes != after_bytes || !same_file(before, after) ||
        !validate_display_topology_store_handle(file, path, error))
        return fail(error, "recovery prefix was rewritten or its file changed; preserve both records");
    return true;
}
} // namespace chast
