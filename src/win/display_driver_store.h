#pragma once
#include "win/display_driver_effect.h"
#include "win/display_driver_pending.h"

namespace chast {
struct DisplayDriverRecoveryAcknowledgment {
    UINT kind = 0; // 1: unchanged install; 2: reviewed unknown uninstall command.
    std::string decision_id;
    std::string actor_sid;
    std::string acknowledged_at;
};

// Paths are internal: production uses display_driver_pending_path(); isolated
// tests supply a disposable directory. No request or helper argv supplies one.
HANDLE create_display_driver_store(const std::wstring& path, const DisplayDriverEffectJournal& journal,
    std::string* error, const DisplayDriverInstallMetadata* install = nullptr,
    HANDLE lifecycle_store = nullptr, const std::string& lifecycle_operation_id = {});
bool append_display_driver_store(HANDLE file, const DisplayDriverEffectJournal& journal, std::string* error);
bool load_display_driver_store(HANDLE file, DisplayDriverEffectJournal& journal, std::string* error);
bool load_display_driver_store_install(HANDLE file, DisplayDriverInstallMetadata& install,
    bool* present, std::string* error);
bool load_display_driver_store_acknowledgment(HANDLE file,
    DisplayDriverRecoveryAcknowledgment& acknowledgment, bool* present, std::string* error);
bool commit_display_driver_store_install(HANDLE file, std::string* error,
    const std::function<bool(const DisplayDriverInstallMetadata&, std::string*)>& commit = {});
bool append_display_driver_store_acknowledgment(HANDLE file, const VirtualDisplayProbe& observed,
    const DisplayDriverRecoveryAcknowledgment& acknowledgment, std::string* error);
bool retire_display_driver_store(HANDLE file, std::string* error);
// Exclusive open also proves no old caller/helper retains the writable handle.
// Never reruns a driver command. Unknown execution stays pending unless the
// restricted, audited unchanged-install path below can retire it safely.
bool recover_display_driver_store(const std::wstring& path, std::string* error,
    const std::function<VirtualDisplayProbe()>& read = {},
    const std::function<bool(const std::vector<std::wstring>&, std::string*)>& stopped = {},
    const std::function<bool(const DisplayDriverInstallMetadata&, std::string*)>& commit = {});
// Explicitly retires an unknown install only if two complete scans still match
// its pre-install baseline. It never runs a driver command or changes displays.
bool acknowledge_unchanged_unknown_display_driver_store(const std::wstring& path,
    std::string* error, const std::function<VirtualDisplayProbe()>& read = {},
    DisplayDriverRecoveryAcknowledgment* acknowledgment = nullptr);
// Explicitly acknowledges an unknown stop/remove only while its matching CDL1
// lifecycle phase is pending, and only after two stable complete inventories
// consistent with the captured driver identities. No driver command is run.
bool acknowledge_unknown_uninstall_driver_store(const std::wstring& path,
    std::string* error, const std::function<VirtualDisplayProbe()>& read = {},
    DisplayDriverRecoveryAcknowledgment* acknowledgment = nullptr);
} // namespace chast
