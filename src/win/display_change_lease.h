#pragma once
#include <windows.h>
#include <memory>
#include <string>
#include <vector>

namespace chast {
inline constexpr wchar_t display_installer_job_name[] = L"Local\\chast-display-installer-v1";
inline constexpr wchar_t display_driver_pending_name[] = L"Local\\chast-display-driver-effect-v1";
// Read-only; false also covers inability to query the installer process tree.
bool display_installer_idle(std::string* error = nullptr);
struct DisplayChangeOccupancy {
    bool modes = false, topology = false, known = false;
};
// Mode owners share a group marker but hold different output markers.
// Topology owners exclude the entire group. Guardians inherit these handles,
// so exclusion lasts through recovery even when the originating process dies.
class DisplayChangeLease {
public:
    ~DisplayChangeLease();
    DisplayChangeLease(const DisplayChangeLease&) = delete;
    DisplayChangeLease& operator=(const DisplayChangeLease&) = delete;
    static std::unique_ptr<DisplayChangeLease> mode(const std::wstring& device, std::string* error);
    static std::unique_ptr<DisplayChangeLease> topology(std::string* error);
    // Recovery opens the exclusive durable journal first, then bypasses only
    // its existence check while still respecting other live display owners.
    static std::unique_ptr<DisplayChangeLease> topology_for_recovery(std::string* error);
    // Share an explicitly supplied topology capability with a nested guardian.
    // Never infer ownership merely from a process-wide marker's existence.
    std::unique_ptr<DisplayChangeLease> share_topology(std::string* error) const;
    bool retain_growth_journal(HANDLE section, std::string* error);
    bool retain_topology_store(HANDLE file, std::string* error);
    HANDLE growth_journal() const { return growth_journal_; }
    HANDLE topology_store() const { return topology_store_; }
    // A read-only observation. Absence means no known lease, not proof of restoration.
    static DisplayChangeOccupancy observe();
    const std::vector<HANDLE>& handles() const { return handles_; }
private:
    DisplayChangeLease() = default;
    std::vector<HANDLE> handles_;
    bool topology_ = false;
    HANDLE growth_journal_ = nullptr;
    HANDLE topology_store_ = nullptr;
};
} // namespace chast
