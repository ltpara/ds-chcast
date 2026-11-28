// Real Windows HWNDs owned by this process; no service, input injection or
// display-mode changes. Exercises the same root routing used by the bridge.
#include "window_fullscreen.h"

#include <cstdio>

namespace {
int failures = 0;
bool interrupt_fullscreen_enter = false;
void check(bool value, const char* message) {
    std::printf("%s %s\n", value ? "ok  " : "FAIL", message);
    if (!value) ++failures;
}
LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* state = reinterpret_cast<chast::WindowFullscreenState*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (state) {
        if (message == WM_SIZE && interrupt_fullscreen_enter &&
            (GetWindowLongPtrW(window, GWL_STYLE) & WS_POPUP) != 0) {
            interrupt_fullscreen_enter = false;
            SetWindowPos(window, nullptr, 60, 60, 640, 480,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            SendMessageW(window, WM_DISPLAYCHANGE, 32, MAKELPARAM(640, 480));
        }
        if (message == chast::kSetWindowFullscreen) return state->Set(window, wparam != 0);
        if (message == chast::kGetWindowFullscreen) return state->enabled();
        if (message == WM_DISPLAYCHANGE) state->Refit(window);
        if (message == WM_DPICHANGED && state->enabled()) {
            state->Refit(window, reinterpret_cast<const RECT*>(lparam));
            return 0;
        }
        if (message == WM_SIZE && wparam != SIZE_MINIMIZED) state->Refit(window);
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
RECT bounds(HWND window) {
    RECT result{};
    GetWindowRect(window, &result);
    return result;
}
bool equal_bounds(const RECT& a, const RECT& b) {
    return EqualRect(&a, &b) != FALSE;
}
bool fills_monitor(HWND window) {
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    return GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info) &&
           equal_bounds(bounds(window), info.rcMonitor);
}

RECT simulated_monitor{0, 0, 900, 700};
RECT alternate_monitor{-1200, 0, 0, 900};
bool monitor_available = true;
int monitor_queries = 0;
bool query_monitor(HWND, const RECT* suggested, RECT* result) {
    ++monitor_queries;
    if (!monitor_available) return false;
    *result = suggested && suggested->left < 0 ? alternate_monitor : simulated_monitor;
    return true;
}

void test_environment_changes(const WNDCLASSW& cls) {
    chast::WindowFullscreenState state(query_monitor);
    HWND window = CreateWindowExW(WS_EX_TOOLWINDOW, cls.lpszClassName, L"Fullscreen environment",
        WS_OVERLAPPEDWINDOW, 150, 160, 640, 480, nullptr, nullptr, cls.hInstance, &state);
    check(window != nullptr, "environment fixture window is created");
    if (!window) return;
    ShowWindow(window, SW_SHOWNOACTIVATE);
    const RECT original = bounds(window);
    check(chast::SetWindowFullscreen(window, true), "environment fixture enters fullscreen");
    check(state.Refit(window) && equal_bounds(bounds(window), simulated_monitor),
          "fullscreen follows the current monitor geometry");
    simulated_monitor = RECT{100, 80, 800, 580};
    const int before_queries = monitor_queries;
    SendMessageW(window, WM_DISPLAYCHANGE, 32, MAKELPARAM(700, 500));
    check(equal_bounds(bounds(window), simulated_monitor) && monitor_queries > before_queries &&
              monitor_queries - before_queries <= 2,
          "display change refits fullscreen without recursive resizing");

    RECT dpi_suggestion{-1100, 40, -300, 640};
    SendMessageW(window, WM_DPICHANGED, MAKEWPARAM(144, 144), reinterpret_cast<LPARAM>(&dpi_suggestion));
    check(equal_bounds(bounds(window), alternate_monitor) && state.enabled(),
          "DPI suggestion selects the monitor, not the proposed ordinary window size");

    const RECT before_failure = bounds(window);
    monitor_available = false;
    check(!state.Refit(window) && state.enabled() && equal_bounds(bounds(window), before_failure),
          "unavailable topology leaves fullscreen and saved placement intact");
    monitor_available = true;
    simulated_monitor = RECT{40, 50, 1040, 750};
    check(state.Refit(window) && equal_bounds(bounds(window), simulated_monitor),
          "later topology retry recovers without leaving fullscreen");

    ShowWindow(window, SW_HIDE);
    simulated_monitor = RECT{20, 30, 920, 630};
    check(state.Refit(window) && !IsWindowVisible(window) &&
              equal_bounds(bounds(window), simulated_monitor),
          "refitting a hidden display never reveals it");
    ShowWindow(window, SW_SHOWNOACTIVATE);
    ShowWindow(window, SW_MINIMIZE);
    const int before_minimized = monitor_queries;
    simulated_monitor = RECT{30, 40, 830, 640};
    check(state.Refit(window) && IsIconic(window) && monitor_queries == before_minimized,
          "topology change keeps a minimized window minimized");
    ShowWindow(window, SW_RESTORE);
    check(!IsIconic(window) && equal_bounds(bounds(window), simulated_monitor),
          "restoring a minimized fullscreen window uses the current topology");

    check(!chast::SetWindowFullscreen(window, false) && equal_bounds(bounds(window), original),
          "environment updates never replace the saved normal placement");
    const int after_exit = monitor_queries;
    check(!state.Refit(window) && monitor_queries == after_exit && equal_bounds(bounds(window), original),
          "ordinary windows are not resized by fullscreen recovery");
    interrupt_fullscreen_enter = true;
    check(chast::SetWindowFullscreen(window, true) && equal_bounds(bounds(window), simulated_monitor),
          "a resize nested inside fullscreen entry cannot leave the final bounds windowed");
    chast::SetWindowFullscreen(window, false);
    DestroyWindow(window);
}
}

int main() {
    const HWND previous_foreground = GetForegroundWindow();
    const auto old_dpi = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSW cls{};
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"ChastFullscreenRegression";
    cls.lpfnWndProc = window_proc;
    if (!RegisterClassW(&cls)) return 1;
    chast::WindowFullscreenState host_state, display_state;
    HWND host = CreateWindowExW(WS_EX_TOOLWINDOW, cls.lpszClassName, L"Fullscreen regression host",
        WS_OVERLAPPEDWINDOW, 60, 70, 800, 600, nullptr, nullptr, cls.hInstance, &host_state);
    HWND a = CreateWindowExW(0, cls.lpszClassName, L"A", WS_CHILD | WS_VISIBLE,
        0, 40, 600, 400, host, nullptr, cls.hInstance, nullptr);
    HWND b = CreateWindowExW(0, cls.lpszClassName, L"B", WS_CHILD,
        0, 40, 600, 400, host, nullptr, cls.hInstance, nullptr);
    HWND display = CreateWindowExW(WS_EX_TOOLWINDOW, cls.lpszClassName, L"Fullscreen regression display",
        WS_OVERLAPPEDWINDOW, 110, 120, 640, 480, host, nullptr, cls.hInstance, &display_state);
    check(host && a && b && display, "host, two embedded tabs and an owned display are created");
    if (host && a && b && display) {
        ShowWindow(host, SW_SHOWNOACTIVATE);
        ShowWindow(display, SW_SHOWNOACTIVATE);
        const RECT initial = bounds(host);
        const LONG_PTR style = GetWindowLongPtrW(host, GWL_STYLE);
        const LONG_PTR child_style = GetWindowLongPtrW(a, GWL_STYLE);
        check(chast::SetWindowFullscreen(a, true) && fills_monitor(host),
              "an embedded tab enters fullscreen on the top-level host");
        check(GetWindowLongPtrW(a, GWL_STYLE) == child_style && GetParent(a) == host,
              "fullscreen preserves the embedded child style and parent");
        check(chast::WindowIsFullscreen(a) && chast::WindowIsFullscreen(b),
              "both tabs report the same host fullscreen state");
        check(chast::SetWindowFullscreen(b, true), "repeated enter is idempotent");
        check(!chast::SetWindowFullscreen(b, false) && !chast::WindowIsFullscreen(a) &&
                  equal_bounds(bounds(host), initial) && GetWindowLongPtrW(host, GWL_STYLE) == style,
              "another tab exits fullscreen and restores the original host bounds and style");

        const RECT display_initial = bounds(display);
        check(chast::SetWindowFullscreen(display, true) && fills_monitor(display) &&
                  !chast::WindowIsFullscreen(host) && equal_bounds(bounds(host), initial),
              "an owned display goes fullscreen independently of its owner");
        check(chast::SetWindowFullscreen(a, true), "host can enter while the display is fullscreen");
        check(!chast::SetWindowFullscreen(display, false) && chast::WindowIsFullscreen(a) &&
                  equal_bounds(bounds(display), display_initial),
              "display exit restores only the display, leaving the host fullscreen");
        chast::SetWindowFullscreen(a, false);

        ShowWindow(host, SW_MAXIMIZE);
        const RECT maximized = bounds(host);
        check(IsZoomed(host) && chast::SetWindowFullscreen(a, true) && fills_monitor(host),
              "maximized host enters monitor-sized fullscreen");
        check(!chast::SetWindowFullscreen(b, false) && IsZoomed(host) &&
                  equal_bounds(bounds(host), maximized),
              "exit restores the prior maximized state");
        ShowWindow(host, SW_RESTORE);
        check(equal_bounds(bounds(host), initial), "normal bounds survive a maximized fullscreen cycle");

        chast::WindowFullscreenState child_state;
        check(!child_state.Set(a, true) && GetWindowLongPtrW(a, GWL_STYLE) == child_style,
              "direct fullscreen on a child HWND is rejected without mutating it");
        check(!chast::SetWindowFullscreen(nullptr, true) && !chast::WindowIsFullscreen(nullptr),
              "missing windows do not report fullscreen");
    }
    if (display) DestroyWindow(display);
    if (host) DestroyWindow(host);
    test_environment_changes(cls);
    if (previous_foreground && IsWindow(previous_foreground)) SetForegroundWindow(previous_foreground);
    UnregisterClassW(cls.lpszClassName, cls.hInstance);
    if (old_dpi) SetThreadDpiAwarenessContext(old_dpi);
    std::printf("fullscreen failures=%d\n", failures);
    return failures ? 1 : 0;
}
