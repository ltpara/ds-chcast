#pragma once

#include <windows.h>

namespace chast {

// These messages belong to the runner's top-level HWND. Embedded Flutter
// sessions query the same owner; an owned display popup is its own GA_ROOT.
inline constexpr UINT kSetWindowFullscreen = WM_APP + 0x61;
inline constexpr UINT kGetWindowFullscreen = WM_APP + 0x62;

inline bool WindowIsFullscreen(HWND caller) {
    const HWND root = caller ? GetAncestor(caller, GA_ROOT) : nullptr;
    return root && SendMessageW(root, kGetWindowFullscreen, 0, 0) != 0;
}

inline bool SetWindowFullscreen(HWND caller, bool enable) {
    const HWND root = caller ? GetAncestor(caller, GA_ROOT) : nullptr;
    return root && SendMessageW(root, kSetWindowFullscreen, enable ? 1 : 0, 0) != 0;
}

// One instance per runner window, accessed only on the window's UI thread.
// Only top-level windows can enter fullscreen. Destroying a window does not
// issue restoration messages or change any other window's state.
class WindowFullscreenState {
public:
    using MonitorQuery = bool (*)(HWND, const RECT*, RECT*);
    explicit WindowFullscreenState(MonitorQuery query = QueryMonitor) : monitor_query_(query) {}
    bool enabled() const { return enabled_; }

    // Refits an existing fullscreen window after DPI/topology/restore events.
    // The suggested DPI rectangle selects the destination monitor only.
    bool Refit(HWND window, const RECT* suggested = nullptr) {
        if (!enabled_ || !IsWindow(window) ||
            (GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD) != 0) return false;
        // SetWindowPos/SetWindowPlacement synchronously send WM_SIZE and can
        // send WM_DPICHANGED. Never recurse or counteract an enter/exit.
        if (changing_bounds_ || IsIconic(window)) return true;
        RECT target{}, current{};
        if (!monitor_query_(window, suggested, &target) ||
            target.right <= target.left || target.bottom <= target.top ||
            !GetWindowRect(window, &current)) return false;
        if (EqualRect(&current, &target)) return true;
        BoundsChange change(changing_bounds_);
        // A background tab's owned display may be hidden. Do not show or
        // activate it while recovering its position.
        if (!SetWindowPos(window, nullptr, target.left, target.top,
                          target.right - target.left, target.bottom - target.top,
                          SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE)) return false;
        // Another synchronous window callback may have changed the bounds
        // again. Let the caller retry instead of claiming that the fit stuck.
        return GetWindowRect(window, &current) && EqualRect(&current, &target);
    }

    bool Set(HWND window, bool enable) {
        const bool actual = SetState(window, enable);
        // Window-position callbacks may run while entry is still in progress.
        // Refit after the transition guard is released, preserving the saved
        // ordinary placement even if a nested callback resized the window.
        if (actual && !changing_bounds_) Refit(window);
        return actual;
    }

private:
    bool SetState(HWND window, bool enable) {
        if (!IsWindow(window)) return false;
        const LONG_PTR current_style = GetWindowLongPtrW(window, GWL_STYLE);
        if ((current_style & WS_CHILD) != 0) return false;
        if (changing_bounds_ || enabled_ == enable) return enabled_;
        BoundsChange change(changing_bounds_);

        if (enable) {
            WINDOWPLACEMENT placement{};
            placement.length = sizeof(placement);
            RECT monitor{};
            if (!GetWindowPlacement(window, &placement) ||
                !monitor_query_(window, nullptr, &monitor) ||
                monitor.right <= monitor.left || monitor.bottom <= monitor.top) {
                return false;
            }
            const LONG_PTR fullscreen_style =
                (current_style & ~(WS_OVERLAPPEDWINDOW | WS_MAXIMIZE | WS_MINIMIZE)) | WS_POPUP;
            if (!SetStyle(window, fullscreen_style)) return false;
            if (!SetWindowPos(window, HWND_TOP, monitor.left, monitor.top,
                              monitor.right - monitor.left,
                              monitor.bottom - monitor.top,
                              SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOOWNERZORDER | SWP_NOACTIVATE)) {
                SetStyle(window, current_style);
                SetWindowPlacement(window, &placement);
                RefreshFrame(window);
                return false;
            }
            saved_style_ = current_style;
            saved_placement_ = placement;
            enabled_ = true;
        } else {
            RECT fullscreen_bounds{};
            if (!GetWindowRect(window, &fullscreen_bounds) ||
                // Let SetWindowPlacement perform the maximize/minimize
                // transition; setting those bits first can suppress resizing.
                !SetStyle(window, saved_style_ & ~(WS_MAXIMIZE | WS_MINIMIZE))) return true;
            if (!SetWindowPlacement(window, &saved_placement_) || !RefreshFrame(window)) {
                SetStyle(window, current_style);
                SetWindowPos(window, HWND_TOP, fullscreen_bounds.left, fullscreen_bounds.top,
                              fullscreen_bounds.right - fullscreen_bounds.left,
                              fullscreen_bounds.bottom - fullscreen_bounds.top,
                              SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
                return true;
            }
            enabled_ = false;
        }
        return enabled_;
    }

private:
    class BoundsChange {
    public:
        explicit BoundsChange(bool& changing) : changing_(changing) { changing_ = true; }
        ~BoundsChange() { changing_ = false; }
    private:
        bool& changing_;
    };
    static bool QueryMonitor(HWND window, const RECT* suggested, RECT* bounds) {
        const HMONITOR monitor = suggested
            ? MonitorFromRect(suggested, MONITOR_DEFAULTTONEAREST)
            : MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoW(monitor, &info)) return false;
        *bounds = info.rcMonitor;
        return true;
    }
    MonitorQuery monitor_query_;
    bool changing_bounds_ = false;
    static bool SetStyle(HWND window, LONG_PTR style) {
        SetLastError(ERROR_SUCCESS);
        return SetWindowLongPtrW(window, GWL_STYLE, style) != 0 || GetLastError() == ERROR_SUCCESS;
    }
    static bool RefreshFrame(HWND window) {
        return SetWindowPos(window, nullptr, 0, 0, 0, 0,
                            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER |
                            SWP_NOACTIVATE | SWP_FRAMECHANGED) != FALSE;
    }
    bool enabled_ = false;
    LONG_PTR saved_style_ = 0;
    WINDOWPLACEMENT saved_placement_{};
};

}  // namespace chast
