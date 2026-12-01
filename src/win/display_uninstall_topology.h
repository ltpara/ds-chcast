#pragma once
#include "win/display_topology.h"
#include <functional>
#include <cstdint>

namespace chast {
struct DisplayUninstallDesktopContext {
    std::string owner_sid;
    uint32_t session_id = 0;
    uint64_t authentication_id = 0;
    uint32_t boot_id = 0;
    // Zero is a possible counter value. Presence is explicit so legacy CUT1
    // evidence is never silently assigned the current boot's identity.
    bool has_boot_id = false;
    bool operator==(const DisplayUninstallDesktopContext&) const = default;
};
struct DisplayUninstallTopology {
    DisplayUninstallDesktopContext desktop;
    display_topology::Snapshot layout;
    // Parallel to layout.paths; includes physical outputs, so future recovery
    // can preserve their identities instead of reconstructing only a count.
    std::vector<std::wstring> interfaces, instances;
};
namespace display_uninstall_topology_detail {
// Testable token-only identity reads used by the boot-bound public reader.
bool read_token_context(HANDLE token, DisplayUninstallDesktopContext& context, std::string* error);
bool read_process_token_context(DisplayUninstallDesktopContext& context, std::string* error);
}
using DisplayUninstallTopologyReader = std::function<bool(std::vector<uint8_t>&, std::string*)>;
// Reads the process token and the documented Windows successful-boot counter.
// No registry or desktop writes. Missing/unreadable evidence fails closed.
bool read_display_uninstall_context(DisplayUninstallDesktopContext& context, std::string* error);
// Requires this process's active, unlocked session and WinSta0\Default as
// both thread and input desktop. Queries only; never switches desktops.
// The caller first verifies this context against the current token; this
// check adds interactive-desktop evidence, not a substitute identity check.
bool display_uninstall_desktop_ready(const DisplayUninstallDesktopContext& context, std::string* error);
bool encode_display_uninstall_topology(const DisplayUninstallTopology& snapshot,
    std::vector<uint8_t>& bytes, std::string* error);
bool decode_display_uninstall_topology(const std::vector<uint8_t>& bytes,
    DisplayUninstallTopology& snapshot, std::string* error);
bool same_display_uninstall_topology(const std::vector<uint8_t>& first,
    const std::vector<uint8_t>& second);
enum class DisplayUninstallDesktopCheck {
    EvidenceMissing, ContextChanged, LayoutChanged, MatchesOriginal, OriginalVirtualOutputsMissing,
};
struct DisplayUninstallDesktopAssessment {
    DisplayUninstallDesktopCheck classification = DisplayUninstallDesktopCheck::EvidenceMissing;
    std::vector<std::wstring> missing_original_virtual_outputs;
    std::string detail;
};
const char* display_uninstall_desktop_check_name(DisplayUninstallDesktopCheck classification);
// Pure comparison: only original virtual outputs may be missing. Every
// surviving output must retain its exact identity, source/target and mode.
// Equivalent mode-array ordering and rational refresh rates are accepted;
// surviving paths must preserve their original relative priority order.
// A match is an observation, not cross-reboot or device-write authorization.
DisplayUninstallDesktopAssessment assess_display_uninstall_desktop(
    const std::vector<uint8_t>& original, const std::vector<uint8_t>& current,
    const std::vector<std::wstring>& original_virtual_instances);
// Reads the current process's login context and complete active CCD layout.
// No display writes or per-user recovery file lookups are performed.
bool capture_display_uninstall_topology(std::vector<uint8_t>& bytes, std::string* error,
    const std::function<bool(display_topology::Snapshot&, std::string*)>& query = {},
    const std::function<bool(const DISPLAYCONFIG_PATH_INFO&, std::wstring&, std::wstring&, std::string*)>& identity = {},
    const std::function<bool(DisplayUninstallDesktopContext&, std::string*)>& context = {});
} // namespace chast
