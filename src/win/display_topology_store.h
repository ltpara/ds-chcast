#pragma once

#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace chast {

enum class DisplayTopologyRecordKind : uint32_t {
    Recovery = 1,
    Growth = 2,
    Terminal = 3,
    PersistentMode = 4,
    Identity = 5, // Optional first frame for new, context-bound transactions.
};

struct DisplayTopologyRecord {
    DisplayTopologyRecordKind kind{};
    uint64_t sequence = 0;
    std::vector<uint8_t> payload;
    // Exclusive end position of the validated on-disk frame, never supplied
    // by a payload. Recovery references bind this exact immutable prefix.
    uint64_t end_offset = 0;
};

// The default journal is per-user because it records a user's active desktop.
// Tests may supply a private temporary path; product callers use the fixed path.
std::wstring display_topology_store_path();
std::wstring display_persistent_mode_store_path();
HANDLE create_display_topology_store(const std::wstring& path, std::string* error);
HANDLE open_display_topology_store(const std::wstring& path, std::string* error);
// Validates an already-held exclusive journal against its expected path and
// current-user ACL. Does not reopen it or grant another writer permission.
bool validate_display_topology_store_handle(HANDLE file, const std::wstring& path, std::string* error);
bool append_display_topology_record(HANDLE file, DisplayTopologyRecordKind kind,
                                    const void* payload, size_t size,
                                    std::string* error);
bool load_display_topology_records(HANDLE file, std::vector<DisplayTopologyRecord>& records,
                                   bool* partial_tail, std::string* error);
bool retire_display_topology_store(HANDLE file, std::string* error);
bool display_topology_store_pending(std::string* error = nullptr);
bool display_recovery_store_pending(std::string* error = nullptr);
bool display_recovery_store_pending_at(const std::wstring& path, std::string* error = nullptr);

} // namespace chast
