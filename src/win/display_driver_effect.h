#pragma once
#include "win/display_growth.h"

namespace chast {
enum class DisplayDriverAction : UINT { Install = 1, Stop = 2, Remove = 3 };
struct DisplayDriverInstallMetadata {
    std::string transaction_id;
    std::string package_sha256;
    bool previous_present = false;
    std::string previous_record_json;
    std::string resulting_record_json;
};
struct DisplayDriverEffectRequest {
    DisplayDriverAction action;
    VirtualDisplayProbe before;
    DWORD timeout_ms = 60000;
    // Internal caller-selected path. Production supplies the fixed protected
    // ProgramData path; isolated memory-only tests leave it empty.
    std::wstring durable_path;
    // A matching protected uninstall journal authorizes stop/remove to cross
    // the otherwise-blocking lifecycle pending marker. The guardian inherits it.
    HANDLE lifecycle_store = nullptr;
    std::string lifecycle_operation_id;
    // Present only for a CLI install that must recover package ownership.
    DisplayDriverInstallMetadata install_metadata;
};
// One command's inherited journal. Process drain and device confirmation are
// separate facts. This section survives caller death while its helper lives;
// it is not an installation ownership record or a cross-reboot journal.
struct DisplayDriverEffectJournal {
    UINT magic = 0x43444531; // CDE1
    DisplayDriverAction action = DisplayDriverAction::Install;
    PackedDisplayInventory before, after;
    volatile LONG execution = 0; // 0 not submitted, 1 intent, 2 proved not run, 3 tree drained.
    volatile LONG outcome = 0; // 0 pending, 1 proved not run, 2 effect observed.
};
bool prepare_display_driver_effect(DisplayDriverEffectJournal& journal,
    const DisplayDriverEffectRequest& request, std::string* error);
bool valid_display_driver_effect(DisplayDriverEffectJournal& journal);
bool display_driver_effect_ready(DisplayDriverEffectJournal& journal, std::string* error,
    const std::function<VirtualDisplayProbe()>& read = {},
    const std::function<bool(const std::vector<std::wstring>&, std::string*)>& stopped = {});
} // namespace chast
