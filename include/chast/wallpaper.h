#pragma once

// Removes the interactive desktop's wallpaper for the duration of a session
// and restores it afterwards (RustDesk's allow-remove-wallpaper). A flat
// background costs far less to encode than a photo, so this lowers the cost of
// static desktop frames without touching the zero-copy capture path.
//
// The original path is written to `state_path` before the wallpaper is
// removed. A host that is killed mid-session leaves that backup behind; the
// next start calls restore_abandoned_wallpaper() to put the wallpaper back.
// The state file is only written by the removal that actually changed the
// desktop, so a second session that sees an already solid color is a no-op.

#include <memory>
#include <string>
#include <cstdint>
#include <functional>

namespace chast {

struct WallpaperCleanupStatus {
    bool observed = false;
    bool lease_released = false;
    bool restoration_required = false;
    bool restored = false;
    bool external_change = false;
    bool restoring = false;
    uint64_t restore_attempts = 0;
    std::string error;
    bool cleanup_pending = false; // also covers an unsaved read with no desktop change
    bool complete() const {
        return observed && lease_released && !cleanup_pending &&
            (!restoration_required || ((restored || external_change) && !restoring && error.empty()));
    }
};

class WallpaperRemoval {
public:
    virtual ~WallpaperRemoval() = default;

    // Put the saved wallpaper back and delete the backup. Idempotent; returns
    // false with a diagnostic when the desktop could not be restored (the
    // backup is kept in that case).
    virtual bool restore(std::string* error) = 0;
    // True while the saved wallpaper still needs restoring. A no-op removal
    // (the desktop was already solid) reports false.
    virtual bool active() const = 0;
    virtual bool restore_skipped() const { return false; }
    // A durable owner can have an unsaved read/preparation even before it
    // changes the desktop. Shared leases must retain that obligation too.
    virtual bool cleanup_pending() const { return active(); }
};

// Value-owned platform boundary for restoration tests and operator contexts.
// Supplying it never calls the real desktop APIs.
struct WallpaperPlatform {
    std::function<bool(std::wstring&, std::string*)> current;
    std::function<bool(const std::wstring&, std::string*)> set;
    std::function<bool(std::wstring&, std::string*)> live_current;
};

struct WallpaperDesktopContext {
    uint32_t process_id = 0, os_session_id = 0;
    uint64_t process_created = 0;
    std::string owner_sid, window_station, desktop;
    bool operator==(const WallpaperDesktopContext&) const = default;
};
enum class WallpaperApi : uint8_t { Capture = 1, Remove, QueryCurrent, Restore };
struct WallpaperIntent {
    std::string object_id;
    WallpaperDesktopContext desktop;
    uint64_t sequence = 0;
    WallpaperApi api = WallpaperApi::Capture;
    std::wstring target; // exact SPI setter argument; queries have no target
    bool cleanup = false;
};
struct WallpaperResult {
    uint64_t sequence = 0;
    WallpaperApi api = WallpaperApi::Capture;
    uint32_t return_value = 0, last_error = 0; // original BOOL/error bits
    std::wstring current; // exact successful query output, never registry history
};
struct WallpaperObjectCleanupStatus {
    bool observed = false, effects_known = false, ordinary_closed = false;
    bool restoration_required = false, restored = false, external_change = false, calling = false;
    std::string object_id, error;
    WallpaperDesktopContext desktop;
    uint64_t api_sequence = 0;
    bool complete() const {
        return observed && effects_known && ordinary_closed && !calling && error.empty() &&
            (!restoration_required || restored || external_change);
    }
};
class IObservedWallpaperRemoval : public WallpaperRemoval {
public:
    virtual WallpaperObjectCleanupStatus durable_status() const = 0;
    virtual WallpaperObjectCleanupStatus durable_cleanup() = 0;
    // Close without waiting for a setter/query currently executing.
    virtual void close_admission() = 0;
};
struct WallpaperObserver {
    std::string object_id;
    std::function<bool(std::shared_ptr<IObservedWallpaperRemoval>)> retain_original;
    std::function<bool(const WallpaperDesktopContext&)> prepare_owner;
    std::function<bool(const WallpaperIntent&)> prepare, not_submitted;
    std::function<bool(const WallpaperResult&)> complete;
    std::function<bool(uint64_t)> recover_cleanup;
};
struct WallpaperApiReturn {
    uint32_t value = 0, last_error = 0;
    std::wstring current;
};
using WallpaperApiProvider = std::function<WallpaperApiReturn(const WallpaperIntent&)>;
using WallpaperDesktopProvider = std::function<bool(WallpaperDesktopContext&, std::string*)>;
bool capture_wallpaper_desktop(WallpaperDesktopContext&, std::string* error);
WallpaperApiReturn invoke_wallpaper_api(const WallpaperIntent&);
// The durable journal holds the original path. No legacy writable backup is
// created or deleted, and destruction never runs an unobserved desktop API.
std::shared_ptr<IObservedWallpaperRemoval> create_observed_wallpaper_removal(
    WallpaperObserver, std::string* error, WallpaperApiProvider synthetic_api = {},
    WallpaperDesktopProvider desktop_provider = {});

// Saves the current wallpaper to `state_path` and clears it. Returns nullptr
// with `error` when there is no wallpaper to remove or the desktop cannot be
// changed; `state_path` must be non-empty.
std::unique_ptr<WallpaperRemoval> create_wallpaper_removal(const std::string& state_path,
                                                           std::string* error);
std::unique_ptr<WallpaperRemoval> create_wallpaper_removal(const std::string& state_path,
    std::string* error, WallpaperPlatform platform);

// Restores a wallpaper left removed by a host that exited without restoring.
// Returns true when there was nothing to do or the restore succeeded.
bool restore_abandoned_wallpaper(const std::string& state_path, std::string* error);
bool restore_abandoned_wallpaper(const std::string& state_path, std::string* error,
    WallpaperPlatform platform);

}  // namespace chast
