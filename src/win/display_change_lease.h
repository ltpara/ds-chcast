#pragma once
#include <windows.h>
#include <memory>
#include <string>
#include <vector>

namespace chast {
class DisplayDriverCompensationSession;
class DisplayDriverRecoveryReservation;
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
    // Caller must validate the matching durable lifecycle capability before
    // using this narrow path, which ignores only the lifecycle pending marker.
    std::unique_ptr<DisplayChangeLease> share_topology_for_driver_lifecycle(std::string* error) const;
    bool retain_growth_journal(HANDLE section, std::string* error);
    bool retain_topology_store(HANDLE file, std::string* error);
    HANDLE growth_journal() const { return growth_journal_; }
    HANDLE topology_store() const { return topology_store_; }
    // A read-only observation. Absence means no known lease, not proof of restoration.
    static DisplayChangeOccupancy observe();
    const std::vector<HANDLE>& handles() const { return handles_; }
private:
    friend class DisplayDriverCompensationSession;
    friend class DisplayDriverRecoveryReservation;
    // Only the preparation owner may bypass its own pending markers after it
    // has acquired both exact journals. Other desktop/command owners remain
    // exclusions; this is not exposed as a general recovery bypass.
    static std::unique_ptr<DisplayChangeLease> topology_for_driver_compensation(std::string* error);
    // The reservation owner must already hold and validate the exact source
    // lifecycle/decision and every selected desktop journal/CDB1 binding.
    // This path permits those durable markers only; command, finalization,
    // process-tree and live display owners remain hard conflicts.
    static std::unique_ptr<DisplayChangeLease> topology_for_driver_recovery_coordination(std::string* error);
    DisplayChangeLease() = default;
    std::vector<HANDLE> handles_;
    bool topology_ = false;
    HANDLE growth_journal_ = nullptr;
    HANDLE topology_store_ = nullptr;
};
} // namespace chast
