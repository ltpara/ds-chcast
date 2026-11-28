// Compile the shipping mode layer against in-memory Win32/display enumeration.
// No test calls the real ChangeDisplaySettingsExW or changes a physical output.
#define NOMINMAX
#include <windows.h>
#include "chast/display_mode.h"
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace {
struct Probe {
    chast::DisplayInfo display;
    DEVMODEW current{};
    std::vector<DEVMODEW> offered;
    bool attached = true, query_fail = false, reject_change = false;
    int changes = 0, queries = 0;
    DWORD flags = 0;
    DEVMODEW sent{};
    std::function<void()> after_query, after_change;
    std::function<void()> after_guard_ack;
    bool reject_guard_start = false, reject_guard_update = false;
    unsigned guard_starts = 0, guard_updates = 0, guard_disarms = 0;
    chast::DisplayModeSnapshot guardian_snapshot;
} probe;
int failures = 0;
void check(bool value, const char* message) {
    std::printf("%s %s\n", value ? "ok  " : "FAIL", message);
    if (!value) ++failures;
}
DEVMODEW mode(DWORD width, DWORD height, DWORD rotation = DMDO_DEFAULT) {
    DEVMODEW result{};
    result.dmSize = sizeof(result);
    result.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY |
        DM_POSITION | DM_DISPLAYORIENTATION | DM_BITSPERPEL | DM_DISPLAYFLAGS | DM_DISPLAYFIXEDOUTPUT;
    result.dmPelsWidth = width; result.dmPelsHeight = height;
    result.dmDisplayFrequency = 60; result.dmBitsPerPel = 32;
    result.dmDisplayOrientation = rotation;
    return result;
}
void reset(DWORD rotation = DMDO_DEFAULT) {
    probe = {};
    probe.display.device_name = L"test-output";
    probe.display.adapter_luid = {7, 9};
    probe.display.rotation_degrees = rotation * 90;
    probe.current = (rotation == DMDO_90 || rotation == DMDO_270)
        ? mode(1080, 1920, rotation) : mode(1920, 1080, rotation);
    probe.offered = {probe.current};
}
BOOL WINAPI query(LPCWSTR name, DWORD index, DEVMODEW* out, DWORD flags) {
    check(flags == 0, "enumeration respects the current orientation and monitor modes");
    if (!probe.attached || std::wstring(name) != probe.display.device_name || probe.query_fail) return FALSE;
    if (index != ENUM_CURRENT_SETTINGS) {
        if (index >= probe.offered.size()) return FALSE;
        *out = probe.offered[index]; return TRUE;
    }
    ++probe.queries;
    *out = probe.current;
    if (probe.after_query) {
        auto callback = std::move(probe.after_query); probe.after_query = {}; callback();
    }
    return TRUE;
}
LONG WINAPI change(LPCWSTR name, DEVMODEW* value, HWND window, DWORD flags, LPVOID extra) {
    check(std::wstring(name) == probe.display.device_name && window == nullptr && extra == nullptr,
          "mode change addresses the named output");
    ++probe.changes; probe.flags = flags; probe.sent = *value;
    if (probe.reject_change) return DISP_CHANGE_BADMODE;
    // The OS changes only fields requested by dmFields, preserving the rest.
    if (value->dmFields & DM_PELSWIDTH) probe.current.dmPelsWidth = value->dmPelsWidth;
    if (value->dmFields & DM_PELSHEIGHT) probe.current.dmPelsHeight = value->dmPelsHeight;
    if (value->dmFields & DM_DISPLAYFREQUENCY) probe.current.dmDisplayFrequency = value->dmDisplayFrequency;
    if (value->dmFields & DM_POSITION) probe.current.dmPosition = value->dmPosition;
    if (value->dmFields & DM_DISPLAYORIENTATION) probe.current.dmDisplayOrientation = value->dmDisplayOrientation;
    if (probe.after_change) {
        auto callback = std::move(probe.after_change); probe.after_change = {}; callback();
    }
    return DISP_CHANGE_SUCCESSFUL;
}
}
namespace chast {
class TestModeGuard final : public IDisplayModeGuard {
public:
    bool update(const DisplayModeSnapshot& snapshot, std::string* error) override {
        ++probe.guard_updates;
        if (probe.reject_guard_update) { if (error) *error = "test guardian lost update"; return false; }
        probe.guardian_snapshot = snapshot;
        if (probe.after_guard_ack) { auto callback = std::move(probe.after_guard_ack); probe.after_guard_ack = {}; callback(); }
        return true;
    }
    void disarm() override { ++probe.guard_disarms; }
};
std::unique_ptr<IDisplayModeGuard> make_display_mode_guard(const DisplayModeSnapshot& snapshot, std::string* error) {
    ++probe.guard_starts;
    if (probe.reject_guard_start) { if (error) *error = "test guardian refuses start"; return {}; }
    probe.guardian_snapshot = snapshot;
    if (probe.after_guard_ack) { auto callback = std::move(probe.after_guard_ack); probe.after_guard_ack = {}; callback(); }
    return std::make_unique<TestModeGuard>();
}
std::vector<DisplayInfo> enumerate_displays() {
    return probe.attached ? std::vector<DisplayInfo>{probe.display} : std::vector<DisplayInfo>{};
}
}
#define EnumDisplaySettingsExW query
#define ChangeDisplaySettingsExW change
#include "../src/capture/display_mode.cc"
#undef EnumDisplaySettingsExW
#undef ChangeDisplaySettingsExW
#include "../src/host/display_mode_recovery.h"

int main() {
    using namespace chast;
    std::string error;
    for (bool explicit_save : {false, true}) {
        reset();
        DisplayModeRecovery recovery(nullptr);
        auto owner = recovery.open();
        bool busy = false, changed = false;
        check(owner->save(probe.display, &error, &busy) && owner->apply({1280, 720, 60}, &error, &changed),
              "registry applies temporary mode before active restore failure");
        probe.reject_change = true;
        check(owner->restore(&error) == ModeRestore::Failed && recovery.status().pending == 1,
              "registry exposes active restore failure");
        probe.current.dmPelsWidth = 1600;
        if (explicit_save) check(owner->save(probe.display, &error, &busy), "fresh explicit save adopts external baseline");
        else check(!owner->apply({800, 600, 60}, &error, &changed), "changed external mode rejects stale apply");
        const auto state = recovery.status();
        check(state.pending == 0 && state.error.empty() && state.skipped == 1 && state.restored == 0,
              "released external ownership clears stale pending and counts skipped only once");
        owner->release(nullptr);
        check(recovery.status().skipped == 1, "owner release does not double-count an external change");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display, &error) && temporary.apply({1280, 720, 60}, &error), "normal mode applies");
        check(temporary.apply({1024, 768, 60}, &error), "repeated mode retains original baseline");
        check(temporary.restore(&error) == ModeRestore::Restored && probe.current.dmPelsWidth == 1920 &&
              probe.current.dmPelsHeight == 1080 && !temporary.active(), "normal restore returns the first baseline");
        check(probe.flags == 0, "mode never writes registry settings");
        check(!temporary.has_saved(), "successful restore releases saved ownership");
        probe.current = mode(1600, 900);
        check(temporary.save(probe.display) && temporary.apply({800, 600, 60}) &&
              temporary.restore() == ModeRestore::Restored && probe.current.dmPelsWidth == 1600,
              "a later change restores its fresh baseline instead of a previous session mode");
    }
    for (DWORD rotation : {DMDO_90, DMDO_270}) {
        reset(rotation);
        DisplayModeChange temporary;
        const auto modes = list_display_modes(probe.display);
        check(modes.size() == 1 && modes[0].width == 1080 && modes[0].height == 1920 && modes[0].current,
              "portrait enumeration is already in desktop orientation");
        check(temporary.save(probe.display) && temporary.apply({720, 1280, 60}) &&
              probe.current.dmPelsWidth == 720 && probe.current.dmPelsHeight == 1280 &&
              temporary.applied_mode().width == 720 && temporary.applied_mode().height == 1280,
              "portrait request does not swap the desktop dimensions twice");
        check(temporary.restore() == ModeRestore::Restored && probe.current.dmPelsWidth == 1080 &&
              probe.current.dmPelsHeight == 1920, "portrait restore preserves orientation");
    }
    for (int external = 0; external < 8; ++external) {
        reset(); DisplayModeChange temporary;
        check(temporary.save(probe.display) && temporary.apply({1280, 720, 60}), "set up externally changed mode");
        switch (external) {
            case 0: probe.current.dmPelsWidth = 1200; break;
            case 1: probe.current.dmDisplayFrequency = 75; break;
            case 2: probe.current.dmDisplayOrientation = DMDO_180; probe.display.rotation_degrees = 180; break;
            case 3: probe.current.dmPosition.x = -1280; break;
            case 4: probe.current.dmBitsPerPel = 24; break;
            case 5: probe.current.dmDisplayFlags = DM_INTERLACED; break;
            case 6: probe.current.dmDisplayFixedOutput = DMDFO_CENTER; break;
            case 7: probe.display.adapter_luid.LowPart++; break;
        }
        const int changes = probe.changes;
        check(temporary.restore(&error) == ModeRestore::Skipped && probe.changes == changes &&
              !temporary.active() && !temporary.has_saved(), "external mode, layout or GPU change is not overwritten");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display), "save before GPU changes");
        probe.display.adapter_luid.HighPart++;
        check(!temporary.apply({1280, 720, 60}, &error) && probe.changes == 0,
              "same device name on another adapter cannot receive the old request");
    }
    reset();
    {
        DisplayModeChange temporary;
        auto stale = probe.display; stale.adapter_luid.LowPart++;
        check(!temporary.save(stale, &error), "save refuses stale output identity");
        check(list_display_modes(stale, &error).empty(), "list refuses stale output identity");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display), "save before external mode change");
        probe.current.dmPelsWidth = 1600;
        check(!temporary.apply({1280, 720, 60}, &error) && probe.changes == 0,
              "mode changed between save and apply must be refreshed");
        check(temporary.save(probe.display) && temporary.apply({800, 600, 60}) &&
              temporary.restore() == ModeRestore::Restored && probe.current.dmPelsWidth == 1600,
              "explicit retry adopts the operator's newer baseline");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display) && temporary.apply({1280, 720, 60}), "save before device disappears");
        probe.attached = false;
        check(temporary.restore(&error) == ModeRestore::Failed && temporary.active() && probe.changes == 1,
              "missing output retains pending recovery without an OS write");
        probe.attached = true;
        check(temporary.restore() == ModeRestore::Restored && probe.current.dmPelsWidth == 1920,
              "same output returning allows recovery retry");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display) && temporary.apply({1280, 720, 60}), "save before driver restore failure");
        probe.reject_change = true;
        check(temporary.restore(&error) == ModeRestore::Failed && temporary.active() && temporary.has_saved(),
              "driver rejection retains the original recovery obligation");
        probe.reject_change = false;
        check(temporary.restore() == ModeRestore::Restored, "driver recovery can be retried");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display), "save before a query races replacement");
        probe.after_query = [] { probe.display.adapter_luid.LowPart++; };
        check(!temporary.apply({1280, 720, 60}, &error) && probe.changes == 0,
              "identity is rechecked after reading the current mode");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display) && temporary.apply({1280, 720, 60}), "save before restore query races replacement");
        probe.after_query = [] { probe.display.adapter_luid.LowPart++; };
        check(temporary.restore(&error) == ModeRestore::Skipped && probe.changes == 1,
              "restore does not write to an adapter replaced while reading mode");
    }

    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display), "save before driver rounds requested mode");
        probe.after_change = [] { probe.current.dmDisplayFrequency = 59; };
        check(temporary.apply({1280, 720, 60}) && temporary.applied_mode().refresh_hz == 59 &&
              temporary.restore() == ModeRestore::Restored && probe.current.dmDisplayFrequency == 60,
              "restore compares the actual mode selected by the driver");
        check(probe.sent.dmFields == (DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY),
              "OS write never reapplies position orientation color or scaling");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display) && temporary.apply({1280, 720, 60}), "prepare partial restore");
        probe.after_change = [] { probe.current.dmPelsWidth = 1800; };
        check(temporary.restore(&error) == ModeRestore::Failed && temporary.active() && !error.empty(),
              "successful OS return with wrong actual mode is not a completed restore");
        check(temporary.restore() == ModeRestore::Restored && probe.current.dmPelsWidth == 1920,
              "retry can finish a driver-rounded restore");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display), "prepare readback failure after successful write");
        probe.after_change = [] { probe.query_fail = true; };
        bool written = false;
        check(!temporary.apply({1280, 720, 60}, &error, &written) && written && temporary.active(),
              "post-write read failure reports the recovery obligation to the host");
        probe.query_fail = false;
        check(temporary.restore() == ModeRestore::Restored, "unconfirmed write is safely recovered by matching expected mode");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display), "prepare failed apply with no OS write");
        probe.reject_change = true;
        bool written = true;
        check(!temporary.apply({1280, 720, 60}, &error, &written) && !written && !temporary.active(),
              "driver rejection does not claim a successful write");
        check(probe.guard_disarms == 1, "rejected initial write disarms its unused guardian");
        check(temporary.restore() == ModeRestore::None && !temporary.has_saved(),
              "unused snapshot is released without restoring");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display), "prepare output replaced during application");
        probe.after_change = [] { probe.display.adapter_luid.LowPart++; };
        bool written = false;
        check(!temporary.apply({1280, 720, 60}, &error, &written) && written && !temporary.active() &&
              temporary.restore() == ModeRestore::None && probe.changes == 1,
              "old original is never applied to output replaced during OS write");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display), "prepare external layout edit during application");
        probe.after_change = [] { probe.current.dmPosition.y = 200; };
        check(!temporary.apply({1280, 720, 60}, &error) && !temporary.active() &&
              temporary.restore() == ModeRestore::None && probe.current.dmPosition.y == 200 && probe.changes == 1,
              "external layout change during application is not adopted as our ownership");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display) && temporary.apply({1280, 720, 60}), "prepare second explicit choice after manual edit");
        probe.current = mode(1600, 900, DMDO_180); probe.display.rotation_degrees = 180;
        check(temporary.save(probe.display) && temporary.apply({800, 600, 60}) && temporary.restore() == ModeRestore::Restored &&
              probe.current.dmPelsWidth == 1600 && probe.current.dmDisplayOrientation == DMDO_180,
              "new explicit choice retains externally updated resolution and orientation as baseline");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display) && temporary.apply({1280, 720, 60}), "prepare outstanding output ownership");
        auto other = probe.display; other.adapter_luid.HighPart++;
        check(!temporary.targets(other) && temporary.targets(probe.display) && !temporary.save(other, &error) && temporary.active(),
              "another target cannot discard an unresolved original snapshot");
        check(temporary.restore() == ModeRestore::Restored, "original target remains restorable after refused retarget");
    }
    reset();
    {
        probe.after_query = [] { probe.current.dmDisplayOrientation = DMDO_180; };
        check(list_display_modes(probe.display, &error).empty() && !error.empty(),
              "mode list cannot mix snapshots from different orientations");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display), "prepare invalid requested modes");
        check(!temporary.apply({0, 720, 60}) && !temporary.apply({1280, 0, 60}) &&
              !temporary.apply({1280, 720, 0}) && !temporary.apply({1280, 720, 1001}) && probe.changes == 0,
              "invalid modes are rejected before OS write");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display), "save before guardian refusal");
        probe.reject_guard_start = true;
        bool written = true;
        check(!temporary.apply({1280, 720, 60}, &error, &written) && !written && probe.changes == 0,
              "missing guardian acknowledgement refuses the OS write");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display), "save before guardian changes topology");
        probe.after_guard_ack = [] { probe.current.dmPosition.x = 333; };
        check(!temporary.apply({1280, 720, 60}, &error) && probe.changes == 0 && probe.guard_disarms == 1,
              "topology is rechecked after guardian acknowledgement before writing");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display) && temporary.apply({1280, 720, 60}), "prepare guardian update failure");
        probe.reject_guard_update = true;
        bool written = true;
        check(!temporary.apply({800, 600, 60}, &error, &written) && !written && probe.changes == 1 && temporary.active(),
              "failed guardian update prevents a second write without losing original recovery");
        probe.reject_guard_update = false;
        check(temporary.restore() == ModeRestore::Restored && probe.current.dmPelsWidth == 1920,
              "a fresh guardian can protect a subsequent recovery attempt");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display), "prepare lost post-write guardian confirmation");
        probe.after_change = [] { probe.reject_guard_update = true; };
        bool written = false;
        check(!temporary.apply({1280, 720, 60}, &error, &written) && written && temporary.active() && probe.changes == 1,
              "post-write guardian failure still reports the completed write for rollback");
        probe.reject_guard_update = false;
        check(temporary.restore() == ModeRestore::Restored, "post-write guardian failure can recover original mode");
    }
    reset();
    {
        DisplayModeChange temporary;
        check(temporary.save(probe.display) && temporary.apply({1280, 720, 60}), "prepare restore interrupted by external edit");
        probe.after_guard_ack = [] { probe.current.dmPelsWidth = 1000; };
        check(temporary.restore() == ModeRestore::Skipped && probe.changes == 1 && probe.current.dmPelsWidth == 1000,
              "restore rechecks the actual mode after guardian acknowledgement");
    }
    reset();
    {
        DisplayModeSnapshot invalid;
        invalid.target = probe.display; invalid.original = invalid.expected = probe.current;
        check(valid_display_mode_snapshot(invalid), "well-formed recovery snapshot is accepted");
        invalid.expected.dmPosition.x = 500;
        check(!valid_display_mode_snapshot(invalid), "guardian refuses a mismatched layout snapshot");
        invalid.expected = probe.current; invalid.original.dmDriverExtra = 64;
        check(!valid_display_mode_snapshot(invalid), "guardian refuses variable driver data outside the snapshot");
    }
    std::printf("display mode failures: %d\n", failures);
    return failures ? 1 : 0;
}
