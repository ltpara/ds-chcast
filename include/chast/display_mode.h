#pragma once

// Selecting a display mode (resolution and refresh rate) of one output.
//
// This is the Win32 mode layer, separate from capture: a viewer picks a mode
// the output reports, the host changes it for the session only and puts the
// original back when the session ends. Output enumeration verifies identity;
// mode writes are separate from capture. A mode change costs the duplication
// its surface, so the caller rebuilds
// capture through IDxgiCapturer::reinitialize().
//
// Widths and heights are in desktop space, the orientation the user sees: a
// panel rotated 90 or 270 reports the swapped pair, the same space
// DisplayInfo::width/height and the viewer's picture use. Win32 enumeration
// with flags 0 is already in that orientation; dimensions are not swapped.

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "chast/capture.h"

namespace chast {

struct DisplayMode {
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t refresh_hz = 0;
    // True for the mode the output runs right now.
    bool current = false;
};

// The wire protocol bounds a mode list to 256 entries; enumeration stops at
// the same point so a driver that reports thousands of modes cannot make the
// host build a message the parser would reject.
inline constexpr size_t kMaxListedDisplayModes = 256;

// Injectable OS boundary; the production save/apply/restore ownership logic
// remains shared. Implementations shared by host workers must be thread-safe.
class IDisplayModeBackend {
public:
    virtual ~IDisplayModeBackend() = default;
    virtual std::vector<DisplayInfo> displays() = 0;
    virtual bool query(const std::wstring& device, DWORD index, DEVMODEW& mode,
                       std::string* error) = 0;
    virtual bool change(const std::wstring& device, const DEVMODEW& mode,
                        std::string* error) = 0;
};

// Modes the output reports for 32-bit, non-interlaced desktops with a refresh
// rate of 1..1000 Hz, deduplicated by size and rate. Sorted largest picture
// first, then highest refresh rate first. Returns an empty list with `error`
// set when the output is gone or reports no current mode.
std::vector<DisplayMode> list_display_modes(const DisplayInfo& display,
                                            std::string* error = nullptr,
                                            std::shared_ptr<IDisplayModeBackend> backend = {});

enum class ModeRestore {
    None,      // no temporary mode remains active
    Restored,  // the saved mode is back
    Skipped,   // the output identity or externally controlled mode/layout changed
    Failed,    // recovery is unresolved; keep the saved mode for a later retry
};

// A guardian acknowledges this before the OS write. During an interrupted
// write it may recognize either the last observed mode or the requested one.
// No other size/layout is assumed to belong to this operation.
struct DisplayModeSnapshot {
    DisplayInfo target;
    DEVMODEW original{}, expected{}, pending{};
    bool has_pending = false;
};
class IDisplayModeGuard {
public:
    virtual ~IDisplayModeGuard() = default;
    virtual bool update(const DisplayModeSnapshot&, std::string* error) = 0;
    virtual void disarm() = 0;
};
using DisplayModeGuardFactory = std::function<std::unique_ptr<IDisplayModeGuard>(
    const DisplayModeSnapshot&, std::string*)>;
bool valid_display_mode_snapshot(const DisplayModeSnapshot& snapshot);

// One temporary mode change of one output. The change is made with
// ChangeDisplaySettingsExW flags 0, so it lasts for the desktop session and is
// never written to the registry. The original is restored only while the
// output still runs the mode this object applied; a mode the operator chose
// in the meantime is left alone.
class DisplayModeChange {
public:
    // Default Win32 writes require an acknowledged independent guardian.
    // Injected backends may supply a guard factory for isolated integration tests.
    explicit DisplayModeChange(std::shared_ptr<IDisplayModeBackend> backend = {},
                               DisplayModeGuardFactory guard = {});
    ~DisplayModeChange();
    DisplayModeChange(const DisplayModeChange&) = delete;
    DisplayModeChange& operator=(const DisplayModeChange&) = delete;

    // Saves the current baseline after checking output identity. Repeated
    // choices preserve it only while our last applied mode/layout is intact.
    // A fresh choice after an external edit adopts that edit as its baseline.
    bool save(const DisplayInfo& display, std::string* error = nullptr);
    // Applies a mode from list_display_modes() of the saved output. On
    // failure before the OS write the display is unchanged. A failed readback
    // can leave active() true; the host must attempt recovery before refusing.
    // `changed` reports a successful OS write, even if readback then fails.
    bool apply(const DisplayMode& mode, std::string* error = nullptr, bool* changed = nullptr);
    // Puts the saved mode back. See ModeRestore for the outcomes. restore()
    // releases both active and saved state in every outcome except Failed.
    // Missing output/query/driver failures retain the pending recovery.
    ModeRestore restore(std::string* error = nullptr);

    // True while a mode applied by this object may still be in effect.
    bool active() const;
    bool has_saved() const;
    const std::wstring& device_name() const;
    // Device name plus adapter LUID; source indexes are not durable identity.
    bool targets(const DisplayInfo& display) const;
    // The mode last applied successfully, in desktop space.
    DisplayMode applied_mode() const;
    // Guardian entry: validate identity/mode and restore only the saved output.
    // Failed recovery updates the expected mode for a later retry; never arms
    // another guardian. Empty backend selects Win32.
    static ModeRestore recover(DisplayModeSnapshot& snapshot,
                               std::shared_ptr<IDisplayModeBackend> backend,
                               std::string* error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace chast
