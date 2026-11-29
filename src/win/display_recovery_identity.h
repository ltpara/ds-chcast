#pragma once
#include "win/display_topology_store.h"
#include "win/display_uninstall_topology.h"
#include <array>

namespace chast {
enum class DisplayRecoveryKind : uint32_t { Topology = 1, PersistentMode = 2 };
struct DisplayRecoveryIdentity {
    std::string transaction_id;
    DisplayRecoveryKind kind = DisplayRecoveryKind::Topology;
    DisplayUninstallDesktopContext context;
    bool operator==(const DisplayRecoveryIdentity&) const = default;
};
// Writes and flushes CRI1 before any recovery snapshot, helper or display write.
// Failure never removes a partially published journal. Product callers supply
// the fixed per-user path; tests may use their own isolated path.
HANDLE create_identified_display_recovery_store(const std::wstring& path,
    DisplayRecoveryKind kind, std::string* error);
// Pure decoding. Legacy records remain explicitly unbound; they are never
// assigned the current token or a new ID. A present identity must be canonical,
// first, unique, and consistent with the kind of every following record.
bool read_display_recovery_identity(const std::vector<DisplayTopologyRecord>& records,
    DisplayRecoveryKind kind, DisplayRecoveryIdentity& identity, bool& present, std::string* error);
// For active recovery only. Bound records must match the current boot/login.
// Terminal-only archival calls the decoder without reading current context.
// Legacy single-transaction recovery retains its existing behavior; callers
// coordinating dependencies must additionally require present == true.
bool validate_display_recovery_context(const std::vector<DisplayTopologyRecord>& records,
    DisplayRecoveryKind kind, std::string* error);
struct DisplayRecoveryReference {
    DisplayRecoveryIdentity identity;
    uint32_t volume = 0, file_index_high = 0, file_index_low = 0;
    uint64_t prefix_bytes = 0, sequence = 0;
    std::array<uint8_t, 32> prefix_sha256{};
    bool operator==(const DisplayRecoveryReference&) const = default;
};
// Caller holds the exclusive journal for the entire capture/validation and
// serializes inherited handles. Product callers use the fixed per-user path.
// These bind identity and exact file bytes only: snapshot semantics, dependency
// order, operator approval, and display capabilities require separate checks.
// Capture requires a complete non-terminal identified journal and the original
// live context. Terminal/unknown/torn evidence cannot create a new dependency.
bool capture_display_recovery_reference(HANDLE file, const std::wstring& path,
    DisplayRecoveryKind kind, DisplayRecoveryReference& reference, std::string* error);
// Validates the entire current journal plus the saved prefix. Later complete
// frames (including Terminal) are accepted only when allow_progress is true;
// a valid checksum on a rewritten prefix or a byte-identical replacement file
// cannot satisfy the reference. No current desktop/device observation or writes.
bool validate_display_recovery_reference(HANDLE file, const std::wstring& path,
    const DisplayRecoveryReference& reference, bool allow_progress, std::string* error);
// CRR1 is canonical, bounded and self-checksummed. It can be embedded in a
// protected coordinator decision; decoding alone neither opens a file nor
// authenticates an administrator. It stores no caller-controlled file path.
bool encode_display_recovery_reference(const DisplayRecoveryReference& reference,
    std::vector<uint8_t>& bytes, std::string* error);
bool decode_display_recovery_reference(const std::vector<uint8_t>& bytes,
    DisplayRecoveryReference& reference, std::string* error);
} // namespace chast
