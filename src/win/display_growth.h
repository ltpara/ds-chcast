#pragma once
#include "win/display_change_lease.h"
#include "win/virtual_display_probe.h"

namespace chast {
inline constexpr uint32_t kDisplayGrowthJournalMagic = 0x43444731; // CDG1: enableidd 1.
inline constexpr uint32_t kDisplayRemovalJournalMagic = 0x43444431; // CDD1: enableidd 0.
// Inherited section, owned by the topology guardian before any driver command.
// Only the caller publishes steps; the installer guardian publishes drain evidence.
struct PackedDisplayInventory {
    UINT adapters = 0, monitors = 0, registered = 0;
    wchar_t adapter[16][200]{};
    wchar_t monitor[kMaxVirtualDisplayMonitors][200]{};
};
bool pack_display_inventory(const VirtualDisplayProbe& probe, PackedDisplayInventory& packed);
bool unpack_display_inventory(const PackedDisplayInventory& packed, VirtualDisplayProbe& probe);
struct DisplayGrowthStep {
    PackedDisplayInventory before, after;
    volatile LONG execution = 0; // 0 unknown, 1 proved not launched, 2 process tree drained.
    volatile LONG observed = 0; // after is complete only once this is published.
};
struct DisplayGrowthJournal {
    UINT magic = kDisplayGrowthJournalMagic; // Direction is fixed for each batch.
    volatile LONG count = 0;
    volatile LONG settled = 0; // Effect was observed before any recovery write.
    PackedDisplayInventory completed;
    DisplayGrowthStep steps[kMaxVirtualDisplayMonitors];
};
bool valid_display_growth_journal(DisplayGrowthJournal& journal);
bool prepare_display_growth_step(DisplayGrowthJournal& journal, const VirtualDisplayProbe& before,
                                 LONG& index, std::string* error, bool adding = true);
bool confirm_display_growth_step(const DisplayChangeLease& owner, const VirtualDisplayProbe& after,
    std::string* error, const std::function<bool(const std::vector<std::wstring>&, std::string*)>& active = {},
    const std::function<bool(const std::vector<std::wstring>&, std::string*)>& inactive = {});
// Does not change displays. Publishes settled evidence after exact readback.
// Unchanged inventory after a submitted command is still pending.
// The optional readers let isolated process tests model delayed PnP and CCD.
bool display_growth_ready(DisplayGrowthJournal& journal, std::string* error,
    const std::function<VirtualDisplayProbe()>& read = {},
    const std::function<bool(const std::vector<std::wstring>&, std::string*)>& active = {},
    const std::function<bool(const std::vector<std::wstring>&, std::string*)>& inactive = {});
} // namespace chast
