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
};

struct DisplayTopologyRecord {
    DisplayTopologyRecordKind kind{};
    uint64_t sequence = 0;
    std::vector<uint8_t> payload;
};

// The default journal is per-user because it records a user's active desktop.
// Tests may supply a private temporary path; product callers use the fixed path.
std::wstring display_topology_store_path();
std::wstring display_persistent_mode_store_path();
HANDLE create_display_topology_store(const std::wstring& path, std::string* error);
HANDLE open_display_topology_store(const std::wstring& path, std::string* error);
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
