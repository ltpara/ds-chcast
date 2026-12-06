// Windows input injection: USB HID usage -> scan position -> host layout -> SendInput.

#include "chast/input.h"

#include <imm.h>

#include <algorithm>
#include <cstring>
#include <cwchar>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "chast/desktop.h"

namespace chast {

namespace {

// Name of the desktop the calling thread is attached to, or empty.
std::string thread_desktop_name() {
    HDESK desktop = GetThreadDesktop(GetCurrentThreadId());
    if (desktop == nullptr) return {};
    DWORD needed = 0;
    GetUserObjectInformationW(desktop, UOI_NAME, nullptr, 0, &needed);
    if (needed < sizeof(wchar_t)) return {};
    std::wstring wide(needed / sizeof(wchar_t), L'\0');
    if (!GetUserObjectInformationW(desktop, UOI_NAME, wide.data(), needed, &needed)) return {};
    wide.resize(std::wcslen(wide.c_str()));
    if (wide.empty()) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()),
                                          nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string name(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), name.data(),
                        bytes, nullptr, nullptr);
    return name;
}

// Desktop names compare like Win32 does (case-insensitively). Two unreadable
// names are not a known change.
bool same_desktop(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return a.empty() && b.empty();
    return _stricmp(a.c_str(), b.c_str()) == 0;
}

struct ScanMapping {
    uint16_t usage;
    uint16_t scan;
    bool extended;
};

// A switch keeps the table readable and lets the compiler see the common
// cases; it also avoids a binary search over an array whose order would then
// have to be maintained by hand.
bool lookup(uint16_t usage, uint16_t& scan, bool& extended) {
    extended = false;
    switch (usage) {
        // Letters.
        case 0x04: scan = 0x1E; return true;  // A
        case 0x05: scan = 0x30; return true;  // B
        case 0x06: scan = 0x2E; return true;  // C
        case 0x07: scan = 0x20; return true;  // D
        case 0x08: scan = 0x12; return true;  // E
        case 0x09: scan = 0x21; return true;  // F
        case 0x0A: scan = 0x22; return true;  // G
        case 0x0B: scan = 0x23; return true;  // H
        case 0x0C: scan = 0x17; return true;  // I
        case 0x0D: scan = 0x24; return true;  // J
        case 0x0E: scan = 0x25; return true;  // K
        case 0x0F: scan = 0x26; return true;  // L
        case 0x10: scan = 0x32; return true;  // M
        case 0x11: scan = 0x31; return true;  // N
        case 0x12: scan = 0x18; return true;  // O
        case 0x13: scan = 0x19; return true;  // P
        case 0x14: scan = 0x10; return true;  // Q
        case 0x15: scan = 0x13; return true;  // R
        case 0x16: scan = 0x1F; return true;  // S
        case 0x17: scan = 0x14; return true;  // T
        case 0x18: scan = 0x16; return true;  // U
        case 0x19: scan = 0x2F; return true;  // V
        case 0x1A: scan = 0x11; return true;  // W
        case 0x1B: scan = 0x2D; return true;  // X
        case 0x1C: scan = 0x15; return true;  // Y
        case 0x1D: scan = 0x2C; return true;  // Z

        // Digit row and the punctuation around it.
        case 0x1E: scan = 0x02; return true;  // 1
        case 0x1F: scan = 0x03; return true;  // 2
        case 0x20: scan = 0x04; return true;  // 3
        case 0x21: scan = 0x05; return true;  // 4
        case 0x22: scan = 0x06; return true;  // 5
        case 0x23: scan = 0x07; return true;  // 6
        case 0x24: scan = 0x08; return true;  // 7
        case 0x25: scan = 0x09; return true;  // 8
        case 0x26: scan = 0x0A; return true;  // 9
        case 0x27: scan = 0x0B; return true;  // 0
        case 0x28: scan = 0x1C; return true;  // Enter
        case 0x29: scan = 0x01; return true;  // Escape
        case 0x2A: scan = 0x0E; return true;  // Backspace
        case 0x2B: scan = 0x0F; return true;  // Tab
        case 0x2C: scan = 0x39; return true;  // Space
        case 0x2D: scan = 0x0C; return true;  // -
        case 0x2E: scan = 0x0D; return true;  // =
        case 0x2F: scan = 0x1A; return true;  // [
        case 0x30: scan = 0x1B; return true;  // ]
        case 0x31: scan = 0x2B; return true;  // backslash
        case 0x32: scan = 0x2B; return true;  // Non-US #
        case 0x33: scan = 0x27; return true;  // ;
        case 0x34: scan = 0x28; return true;  // '
        case 0x35: scan = 0x29; return true;  // grave
        case 0x36: scan = 0x33; return true;  // ,
        case 0x37: scan = 0x34; return true;  // .
        case 0x38: scan = 0x35; return true;  // /
        case 0x39: scan = 0x3A; return true;  // Caps Lock

        // Function keys.
        case 0x3A: scan = 0x3B; return true;  // F1
        case 0x3B: scan = 0x3C; return true;  // F2
        case 0x3C: scan = 0x3D; return true;  // F3
        case 0x3D: scan = 0x3E; return true;  // F4
        case 0x3E: scan = 0x3F; return true;  // F5
        case 0x3F: scan = 0x40; return true;  // F6
        case 0x40: scan = 0x41; return true;  // F7
        case 0x41: scan = 0x42; return true;  // F8
        case 0x42: scan = 0x43; return true;  // F9
        case 0x43: scan = 0x44; return true;  // F10
        case 0x44: scan = 0x57; return true;  // F11
        case 0x45: scan = 0x58; return true;  // F12

        case 0x46: scan = 0x37; extended = true; return true;  // Print Screen
        case 0x47: scan = 0x46; return true;                   // Scroll Lock
        // 0x48 Pause: needs the E1 prefix, which SendInput cannot emit as a
        // scan code. make_keyboard_input() uses VK_PAUSE instead.

        // Navigation block (all extended).
        case 0x49: scan = 0x52; extended = true; return true;  // Insert
        case 0x4A: scan = 0x47; extended = true; return true;  // Home
        case 0x4B: scan = 0x49; extended = true; return true;  // Page Up
        case 0x4C: scan = 0x53; extended = true; return true;  // Delete
        case 0x4D: scan = 0x4F; extended = true; return true;  // End
        case 0x4E: scan = 0x51; extended = true; return true;  // Page Down
        case 0x4F: scan = 0x4D; extended = true; return true;  // Right
        case 0x50: scan = 0x4B; extended = true; return true;  // Left
        case 0x51: scan = 0x50; extended = true; return true;  // Down
        case 0x52: scan = 0x48; extended = true; return true;  // Up

        // Keypad.
        case 0x53: scan = 0x45; extended = true; return true;  // Num Lock
        case 0x54: scan = 0x35; extended = true; return true;  // KP /
        case 0x55: scan = 0x37; return true;                   // KP *
        case 0x56: scan = 0x4A; return true;                   // KP -
        case 0x57: scan = 0x4E; return true;                   // KP +
        case 0x58: scan = 0x1C; extended = true; return true;  // KP Enter
        case 0x59: scan = 0x4F; return true;                   // KP 1
        case 0x5A: scan = 0x50; return true;                   // KP 2
        case 0x5B: scan = 0x51; return true;                   // KP 3
        case 0x5C: scan = 0x4B; return true;                   // KP 4
        case 0x5D: scan = 0x4C; return true;                   // KP 5
        case 0x5E: scan = 0x4D; return true;                   // KP 6
        case 0x5F: scan = 0x47; return true;                   // KP 7
        case 0x60: scan = 0x48; return true;                   // KP 8
        case 0x61: scan = 0x49; return true;                   // KP 9
        case 0x62: scan = 0x52; return true;                   // KP 0
        case 0x63: scan = 0x53; return true;                   // KP .
        case 0x64: scan = 0x56; return true;                   // Non-US backslash
        case 0x65: scan = 0x5D; extended = true; return true;  // Application
        case 0x67: scan = 0x59; return true;                   // KP =
        case 0x68: scan = 0x64; return true;  // F13
        case 0x69: scan = 0x65; return true;
        case 0x6A: scan = 0x66; return true;
        case 0x6B: scan = 0x67; return true;
        case 0x6C: scan = 0x68; return true;
        case 0x6D: scan = 0x69; return true;
        case 0x6E: scan = 0x6A; return true;
        case 0x6F: scan = 0x6B; return true;
        case 0x70: scan = 0x6C; return true;
        case 0x71: scan = 0x6D; return true;
        case 0x72: scan = 0x6E; return true;
        case 0x73: scan = 0x76; return true;  // F24
        case 0x85: scan = 0x7E; return true;  // Keypad comma
        case 0x87: scan = 0x73; return true;  // International 1 (Ro)
        case 0x89: scan = 0x7D; return true;  // International 3 (Yen)
        case 0x8A: scan = 0x79; return true;  // Convert
        case 0x8B: scan = 0x7B; return true;  // Non-convert

        // Modifiers.
        case 0xE0: scan = 0x1D; return true;                   // Left Ctrl
        case 0xE1: scan = 0x2A; return true;                   // Left Shift
        case 0xE2: scan = 0x38; return true;                   // Left Alt
        case 0xE3: scan = 0x5B; extended = true; return true;  // Left GUI
        case 0xE4: scan = 0x1D; extended = true; return true;  // Right Ctrl
        case 0xE5: scan = 0x36; return true;                   // Right Shift
        case 0xE6: scan = 0x38; extended = true; return true;  // Right Alt
        case 0xE7: scan = 0x5C; extended = true; return true;  // Right GUI

        default:
            return false;
    }
}

// `v` comes from the peer unchecked: scale in i64 so the multiplication cannot
// overflow, and clamp to the 0..=65535 range MOUSEEVENTF_ABSOLUTE takes.
// `extent` is 0 when the virtual screen metrics are unavailable.
bool to_absolute(int32_t v, int32_t origin, int32_t extent, int32_t& out) {
    if (extent <= 0) {
        return false;
    }
    const int64_t value =
        (static_cast<int64_t>(v) - origin) * 65535 / static_cast<int64_t>(extent);
    out = static_cast<int32_t>(value < 0 ? 0 : (value > 65535 ? 65535 : value));
    return true;
}

DWORD mouse_flag(MouseAction action, uint16_t buttons) {
    switch (action) {
        case MouseAction::ButtonDown:
            if (buttons & kMouseLeft) return MOUSEEVENTF_LEFTDOWN;
            if (buttons & kMouseRight) return MOUSEEVENTF_RIGHTDOWN;
            if (buttons & kMouseMiddle) return MOUSEEVENTF_MIDDLEDOWN;
            return MOUSEEVENTF_XDOWN;
        case MouseAction::ButtonUp:
            if (buttons & kMouseLeft) return MOUSEEVENTF_LEFTUP;
            if (buttons & kMouseRight) return MOUSEEVENTF_RIGHTUP;
            if (buttons & kMouseMiddle) return MOUSEEVENTF_MIDDLEUP;
            return MOUSEEVENTF_XUP;
        default:
            return 0;
    }
}

uint16_t modifier_usage(uint16_t bit) {
    switch (bit) {
        case kModifierLeftCtrl: return 0xE0;
        case kModifierLeftShift: return 0xE1;
        case kModifierLeftAlt: return 0xE2;
        case kModifierLeftGui: return 0xE3;
        case kModifierRightCtrl: return 0xE4;
        case kModifierRightShift: return 0xE5;
        case kModifierRightAlt: return 0xE6;
        case kModifierRightGui: return 0xE7;
        default: return 0;
    }
}

uint16_t modifier_vk(uint16_t bit) {
    switch (bit) {
        case kModifierLeftCtrl: return VK_LCONTROL;
        case kModifierLeftShift: return VK_LSHIFT;
        case kModifierLeftAlt: return VK_LMENU;
        case kModifierLeftGui: return VK_LWIN;
        case kModifierRightCtrl: return VK_RCONTROL;
        case kModifierRightShift: return VK_RSHIFT;
        case kModifierRightAlt: return VK_RMENU;
        case kModifierRightGui: return VK_RWIN;
        default: return 0;
    }
}

uint16_t lock_usage(uint16_t bit) {
    switch (bit) {
        case kLockCaps: return 0x39;
        case kLockNum: return 0x53;
        case kLockScroll: return 0x47;
        default: return 0;
    }
}

uint16_t lock_bit_for_usage(uint16_t usage) {
    switch (usage) {
        case 0x39: return kLockCaps;
        case 0x53: return kLockNum;
        case 0x47: return kLockScroll;
        default: return 0;
    }
}

uint16_t lock_bit_for_vk(uint16_t vk) {
    switch (vk) {
        case VK_CAPITAL: return kLockCaps;
        case VK_NUMLOCK: return kLockNum;
        case VK_SCROLL: return kLockScroll;
        default: return 0;
    }
}

// Virtual keys that Windows distinguishes from their non-extended twins.
// Sending the arrow block without this flag produces the NumLock keypad keys.
bool extended_virtual_key(uint16_t vk) {
    switch (vk) {
        case VK_RMENU:
        case VK_RCONTROL:
        case VK_INSERT:
        case VK_DELETE:
        case VK_HOME:
        case VK_END:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_LEFT:
        case VK_RIGHT:
        case VK_UP:
        case VK_DOWN:
        case VK_NUMLOCK:
        case VK_DIVIDE:
        case VK_LWIN:
        case VK_RWIN:
        case VK_APPS:
        case VK_SNAPSHOT:
            return true;
        default:
            return false;
    }
}

bool keypad_virtual_key(uint16_t vk) {
    return (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) || vk == VK_DECIMAL;
}

bool system_lock_state(uint16_t bit) {
    // GetKeyState's low bit is the toggle state. GetAsyncKeyState's low bit
    // means "pressed since a previous query", which is not a lock state.
    switch (bit) {
        case kLockCaps: return (GetKeyState(VK_CAPITAL) & 0x0001) != 0;
        case kLockNum: return (GetKeyState(VK_NUMLOCK) & 0x0001) != 0;
        case kLockScroll: return (GetKeyState(VK_SCROLL) & 0x0001) != 0;
        default: return false;
    }
}

bool read_system_locks(uint16_t& locks) {
    // This worker has no window receiving keyboard messages. Read the state
    // of the foreground input queue rather than its stale thread snapshot.
    const DWORD foreground = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    const DWORD current = GetCurrentThreadId();
    if (foreground == 0) return false;
    MSG message{};
    PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    const bool attach = foreground != current;
    if (attach && !AttachThreadInput(current, foreground, TRUE)) return false;
    locks = (system_lock_state(kLockCaps) ? kLockCaps : 0) |
            (system_lock_state(kLockNum) ? kLockNum : 0) |
            (system_lock_state(kLockScroll) ? kLockScroll : 0);
    if (attach) AttachThreadInput(current, foreground, FALSE);
    return true;
}

// Touch contacts (and synthetic pointers for the pen) live in screen
// coordinates; the virtual screen is the union of the monitors and can have
// a negative origin when one sits left of or above the primary.
bool virtual_screen_rect(int32_t& left, int32_t& top, int32_t& width, int32_t& height) {
    left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    return width > 0 && height > 0;
}

HKL foreground_keyboard_layout() {
    const HWND foreground = GetForegroundWindow();
    const DWORD thread = foreground ? GetWindowThreadProcessId(foreground, nullptr) : 0;
    return GetKeyboardLayout(thread);
}

bool foreground_ime_is_open() {
    const HWND foreground = GetForegroundWindow();
    if (foreground == nullptr) return false;
    const DWORD thread = GetWindowThreadProcessId(foreground, nullptr);
    GUITHREADINFO gui{};
    gui.cbSize = sizeof(gui);
    const HWND focused = thread != 0 && GetGUIThreadInfo(thread, &gui) &&
                                 gui.hwndFocus != nullptr
                             ? gui.hwndFocus : foreground;
    HWND context_window = focused;
    HIMC context = ImmGetContext(context_window);
    if (context == nullptr && focused != foreground) {
        context_window = foreground;
        context = ImmGetContext(context_window);
    }
    if (context == nullptr) return false;
    const bool open = ImmGetOpenStatus(context) != FALSE;
    ImmReleaseContext(context_window, context);
    return open;
}

bool layout_uses_altgr(HKL layout) {
    if (layout == nullptr) return false;
    static std::mutex cache_mutex;
    static std::unordered_map<HKL, bool> cache;
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        const auto found = cache.find(layout);
        if (found != cache.end()) return found->second;
    }

    bool uses_altgr = false;
    for (wchar_t character = 0x20; character <= 0xFF; ++character) {
        const SHORT mapping = VkKeyScanExW(character, layout);
        if (mapping == -1) continue;
        const WORD modifiers = static_cast<WORD>(mapping) >> 8;
        if ((modifiers & 0x06) == 0x06) {
            uses_altgr = true;
            break;
        }
    }
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        cache.emplace(layout, uses_altgr);
    }
    return uses_altgr;
}

bool hid_usage_to_virtual_key(uint16_t usage, HKL layout, WORD& virtual_key) {
    // Num Lock needs EXTENDEDKEY when injected, but E0 45 has no layout
    // mapping on Windows. Its named virtual key is independent of layout.
    if (usage == 0x53) {
        virtual_key = VK_NUMLOCK;
        return true;
    }
    if (usage == 0x48) {
        virtual_key = VK_PAUSE;
        return true;
    }
    uint16_t scan = 0;
    bool extended = false;
    if (!lookup(usage, scan, extended)) return false;
    if (layout == nullptr) layout = foreground_keyboard_layout();
    const UINT layout_scan = scan | (extended ? 0xE000u : 0u);
    const UINT mapped = MapVirtualKeyExW(layout_scan, MAPVK_VSC_TO_VK_EX, layout);
    if (mapped == 0 || mapped > 0xFF) return false;
    virtual_key = static_cast<WORD>(mapped);
    return true;
}

bool make_hid_input_with_virtual_key(uint16_t usage, WORD virtual_key, bool down,
                                     INPUT& input) {
    if (virtual_key == 0) return false;
    uint16_t scan = 0;
    bool extended = false;
    if (usage != 0x48 && !lookup(usage, scan, extended)) return false;
    input = INPUT{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = virtual_key;
    input.ki.wScan = scan;
    input.ki.dwFlags = (extended || extended_virtual_key(virtual_key))
                           ? KEYEVENTF_EXTENDEDKEY : 0;
    if (!down) input.ki.dwFlags |= KEYEVENTF_KEYUP;
    input.ki.dwExtraInfo = kInputInjectionTag;
    return true;
}

}  // namespace

bool hid_to_scancode(uint16_t hid_usage, uint16_t& scan_code, bool& extended) {
    return lookup(hid_usage, scan_code, extended);
}

uint16_t windows_key_to_hid(uint32_t vk, uint32_t scan, bool extended) {
    if (vk == VK_PAUSE) return 0x48;
    if (vk == VK_NUMLOCK) return 0x53;
    // Windows' AltGr companion is not a real left Ctrl.
    if (scan == 0x021D) return 0;
    for (uint16_t usage = 1; usage <= 0xE7; ++usage) {
        uint16_t candidate = 0;
        bool candidate_extended = false;
        if (lookup(usage, candidate, candidate_extended) && candidate == scan &&
            candidate_extended == extended) return usage;
    }
    return 0;
}

bool make_keyboard_input(uint16_t usage, bool down, INPUT& input) {
    if (foreground_ime_is_open()) return make_scancode_input(usage, down, input);
    return make_keyboard_input(usage, down, input, foreground_keyboard_layout());
}

bool make_keyboard_input(uint16_t usage, bool down, INPUT& input, HKL layout) {
    WORD virtual_key = 0;
    return hid_usage_to_virtual_key(usage, layout, virtual_key) &&
           make_hid_input_with_virtual_key(usage, virtual_key, down, input);
}

bool make_scancode_input(uint16_t usage, bool down, INPUT& input) {
    input = INPUT{};
    input.type = INPUT_KEYBOARD;
    input.ki.dwExtraInfo = kInputInjectionTag;
    if (usage == 0x48) {
        input.ki.wVk = VK_PAUSE;
    } else {
        uint16_t scan = 0;
        bool extended = false;
        if (!lookup(usage, scan, extended)) return false;
        input.ki.wScan = scan;
        input.ki.dwFlags = KEYEVENTF_SCANCODE |
                              (extended ? KEYEVENTF_EXTENDEDKEY : 0);
    }
    if (!down) input.ki.dwFlags |= KEYEVENTF_KEYUP;
    return true;
}

uint16_t modifier_bit_for_usage(uint16_t hid_usage) {
    if (hid_usage >= 0xE0 && hid_usage <= 0xE7) {
        return static_cast<uint16_t>(1u << (hid_usage - 0xE0));
    }
    return 0;
}

uint16_t modifier_bit_for_vk(uint16_t vk) {
    switch (vk) {
        case VK_LCONTROL: case VK_CONTROL: return kModifierLeftCtrl;
        case VK_LSHIFT: case VK_SHIFT: return kModifierLeftShift;
        case VK_LMENU: case VK_MENU: return kModifierLeftAlt;
        case VK_LWIN: return kModifierLeftGui;
        case VK_RCONTROL: return kModifierRightCtrl;
        case VK_RSHIFT: return kModifierRightShift;
        case VK_RMENU: return kModifierRightAlt;
        case VK_RWIN: return kModifierRightGui;
        default: return 0;
    }
}

bool make_legacy_keyboard_input(uint16_t virtual_key, bool down, INPUT& input) {
    if (virtual_key == 0 || virtual_key > 0xFF || virtual_key == VK_PACKET ||
        virtual_key == VK_PROCESSKEY) {
        return false;
    }
    input = INPUT{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = virtual_key;
    input.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
    if (extended_virtual_key(virtual_key)) input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    input.ki.dwExtraInfo = kInputInjectionTag;
    return true;
}

std::unique_ptr<InputInjector> InputInjector::create(bool dry_run, std::string* error,
    std::function<void(const INPUT&)> dry_run_observer,
    std::function<HKL()> keyboard_layout_provider,
    std::function<bool()> ime_open_provider,
    std::function<void(const char*)> release_trace_observer,
    InputSideEffectObserver side_effect_observer,
    DryRunInputApiResultProvider dry_run_api_result_provider,
    DryRunInputDesktopProvider dry_run_desktop_provider) {
    if (static_cast<bool>(side_effect_observer.prepare) !=
        static_cast<bool>(side_effect_observer.complete)) {
        if (error != nullptr) {
            *error = "input side-effect observer requires both prepare and complete callbacks";
        }
        return nullptr;
    }
    std::unique_ptr<InputInjector> injector(new InputInjector());
    injector->dry_run_ = dry_run;
    injector->dry_run_observer_ = std::move(dry_run_observer);
    injector->release_trace_observer_ = std::move(release_trace_observer);
    injector->keyboard_layout_provider_ = std::move(keyboard_layout_provider);
    injector->ime_open_provider_ = std::move(ime_open_provider);
    injector->side_effect_observer_ = std::move(side_effect_observer);
    injector->dry_run_api_result_provider_ = std::move(dry_run_api_result_provider);
    if (dry_run) injector->dry_run_desktop_provider_ = std::move(dry_run_desktop_provider);
    try {
        injector->thread_ = std::thread(&InputInjector::run, injector.get());
    } catch (const std::exception& e) {
        *error = std::string("input thread: ") + e.what();
        return nullptr;
    }
    return injector;
}

UINT InputInjector::send(const INPUT& input) {
    INPUT tagged = input;
    if (tagged.type == INPUT_KEYBOARD) tagged.ki.dwExtraInfo = kInputInjectionTag;
    size_t raw_key = raw_held_keys_.size();
    const bool keyboard_down = tagged.type == INPUT_KEYBOARD && !(tagged.ki.dwFlags & KEYEVENTF_KEYUP);
    if (tagged.type == INPUT_KEYBOARD) {
        constexpr DWORD identity = KEYEVENTF_UNICODE | KEYEVENTF_SCANCODE | KEYEVENTF_EXTENDEDKEY;
        const auto found = std::find_if(raw_held_keys_.begin(), raw_held_keys_.end(), [&](const INPUT& p) {
            return p.ki.wVk == tagged.ki.wVk && p.ki.wScan == tagged.ki.wScan &&
                (p.ki.dwFlags & identity) == (tagged.ki.dwFlags & identity);
        });
        raw_key = static_cast<size_t>(found - raw_held_keys_.begin());
        if (keyboard_down && raw_key == raw_held_keys_.size()) raw_held_keys_.reserve(raw_held_keys_.size() + 1);
    }
    InputSideEffectIntent intent;
    intent.api = InputSideEffectApi::SendInput;
    intent.inputs.push_back(tagged);
    if (!prepare_side_effect(intent)) return 0;
    // A dry run stops at the OS boundary: everything above it (mapping,
    // coordinate conversion, held-key tracking) runs exactly as it does for a
    // real event, so a loopback check covers all of our code and none of the
    // desktop's.
    UINT inserted = 0;
    DWORD api_error = ERROR_SUCCESS;
    if (dry_run_) {
        try {
            if (dry_run_observer_) dry_run_observer_(tagged);
            const DryRunInputApiResult simulated = dry_run_api_result_provider_
                ? dry_run_api_result_provider_(intent)
                : DryRunInputApiResult{1u, ERROR_SUCCESS};
            inserted = static_cast<UINT>(simulated.return_value);
            api_error = simulated.last_error;
        } catch (...) {
            side_effect_observer_failed_ = true;
            side_effect_state_unknown_ = ordinary_input_closed_ = true;
            operation_side_effects_succeeded_ = false;
            return 0;
        }
    } else {
        SetLastError(ERROR_SUCCESS);
        inserted = SendInput(1, &tagged, sizeof(tagged));
        if (inserted == 0) api_error = GetLastError();
    }
    if (inserted == 0) {
        // The desktop can change between the check in run() and this call;
        // SendInput then drops the event. Look again before the next one.
        desktop_check_due_ = true;
    }
    if (inserted == 1 && tagged.type == INPUT_KEYBOARD) {
        if (keyboard_down) {
            if (raw_key == raw_held_keys_.size()) raw_held_keys_.push_back(tagged);
        } else if (raw_key != raw_held_keys_.size()) raw_held_keys_.erase(raw_held_keys_.begin() + raw_key);
    }
    complete_side_effect(intent, inserted, api_error, inserted == 1);
    return inserted;
}

bool InputInjector::prepare_side_effect(InputSideEffectIntent& intent) {
    if (operation_side_effect_count_ != UINT32_MAX) {
        ++operation_side_effect_count_;
    } else {
        operation_side_effects_succeeded_ = false;
        side_effect_observer_failed_ = true;
        return false;
    }
    if ((ordinary_input_closed_ && !retirement_cleanup_) || side_effect_observer_failed_ ||
        side_effect_state_unknown_ || side_effect_sequence_ == UINT64_MAX) {
        operation_side_effects_succeeded_ = false;
        side_effect_observer_failed_ = true;
        return false;
    }
    intent.sequence = ++side_effect_sequence_;
    intent.cleanup = retirement_cleanup_;
    // Reserve three bounded release passes for every owned desktop, plus the
    // possible new key and a veto record. A desktop needs five mouse ups, up
    // to three attempts per touch contact, one pen up and one fallback release.
    size_t release_calls = held_keys_.size() + raw_held_keys_.size() + 9 + 3 *
        std::count_if(touch_slots_.begin(), touch_slots_.end(), [](const auto& s) { return s.used; });
    for (const auto& desktop : abandoned_) release_calls += desktop.keys.size() + desktop.raw_keys.size() + 7 + 3 *
        std::count_if(desktop.touch.begin(), desktop.touch.end(), [](const auto& s) { return s.used; });
    intent.cleanup_records_required = 6 * release_calls + 1;
    if (!side_effect_observer_.prepare) return true;
    if (dry_run_) {
        // The test boundary never reaches a desktop. Give journal tests a
        // deterministic synthetic desktop identity instead of depending on
        // the caller's Window Station or interactive desktop permissions.
        intent.input_desktop_name = dry_run_desktop_provider_ && !attached_desktop_.empty()
            ? attached_desktop_ : std::string("Default");
        try {
            if (side_effect_observer_.prepare(intent)) return true;
        } catch (...) {
        }
        operation_side_effects_succeeded_ = false;
        side_effect_observer_failed_ = true;
        ordinary_input_closed_ = true;
        return false;
    }
    const InputDesktopStatus desktop = input_desktop_status();
    if (desktop.kind == InputDesktopKind::Unavailable || desktop.name.empty() ||
        !on_input_desktop()) {
        operation_side_effects_succeeded_ = false;
        side_effect_observer_failed_ = true;
        ordinary_input_closed_ = side_effect_state_unknown_ = true;
        return false;
    }
    intent.input_desktop_name = desktop.name;
    try {
        if (side_effect_observer_.prepare(intent)) return true;
    } catch (...) {
        // Treat a lost/throwing preflight channel as an unresolved safety
        // boundary. The OS API must not run after the journal becomes unsure.
    }
    operation_side_effects_succeeded_ = false;
    side_effect_observer_failed_ = true;
    ordinary_input_closed_ = true;
    return false;
}

void InputInjector::complete_side_effect(const InputSideEffectIntent& intent,
                                         uint32_t return_value,
                                         uint32_t last_error,
                                         bool api_succeeded) {
    if (!api_succeeded) operation_side_effects_succeeded_ = false;
    if (!side_effect_observer_.complete) return;
    const InputSideEffectResult result{intent.sequence, intent.api, return_value,
                                       last_error, api_succeeded};
    try {
        if (side_effect_observer_.complete(result)) return;
    } catch (...) {
        // The call may already have changed desktop state. Leave the prepare
        // record unresolved for the external recovery owner.
    }
    operation_side_effects_succeeded_ = false;
    side_effect_observer_failed_ = true;
    ordinary_input_closed_ = true;
}

HKL InputInjector::keyboard_layout() const {
    if (keyboard_layout_provider_) {
        const HKL layout = keyboard_layout_provider_();
        if (layout != nullptr) return layout;
    }
    return foreground_keyboard_layout();
}

bool InputInjector::keyboard_ime_open() const {
    return ime_open_provider_ ? ime_open_provider_() : foreground_ime_is_open();
}

void InputInjector::follow_input_desktop_if_due() {
    const auto now = std::chrono::steady_clock::now();
    if (!desktop_check_due_ &&
        now - last_desktop_follow_ < std::chrono::milliseconds(250)) {
        return;
    }
    desktop_check_due_ = false;
    last_desktop_follow_ = now;
    std::string name;
    bool switched = false;
    if (!attach_input_desktop(name, switched)) {
        // A tray host cannot open Winlogon; events keep going to the old
        // desktop (and are dropped there) until the user comes back.
        return;
    }
    enter_desktop(name, switched);
}

bool InputInjector::attach_input_desktop(std::string& name, bool& switched) {
    switched = false;
    if (dry_run_ && dry_run_desktop_provider_) {
        name = dry_run_desktop_provider_();
        return true;
    }
    std::string error;
    if (!follow_input_desktop(&error, &switched)) return false;
    name = thread_desktop_name();
    return true;
}

void InputInjector::enter_desktop(const std::string& name, bool switched, bool stopped_retry) {
    if (!desktop_known_) {
        // The first look happens before the first event: nothing is held.
        desktop_known_ = true;
        attached_desktop_ = name;
        return;
    }
    // Two unreadable names only count as a change when the thread moved.
    if (same_desktop(name, attached_desktop_) && !(switched && name.empty())) {
        if (stopped_retry) recover_desktop_state(name, true);
        return;
    }
    // Keys and buttons belong to the desktop they were pressed on and can
    // only be lifted there. The new one starts with everything up, so set the
    // old state aside for its desktop and let the peer's next modifier bitmap
    // press what is still held. The OS may cancel injected contacts with the
    // old desktop; lifting them on the new one would create phantom touches
    // there, so they wait for their own desktop as well.
    if (has_held_input()) abandon_current_desktop_state();
    held_keys_.clear();
    raw_held_keys_.clear();
    held_buttons_ = 0;
    locks_seeded_ = false;
    for (TouchSlot& slot : touch_slots_) {
        slot = TouchSlot{};
    }
    pen_down_ = false;
    fallback_pointer_ = FallbackPointer::None;
    attached_desktop_ = name;
    recover_desktop_state(name, stopped_retry);
}

void InputInjector::abandon_current_desktop_state() {
    auto state = attached_desktop_.empty()
        ? abandoned_.end()
        : std::find_if(abandoned_.begin(), abandoned_.end(), [this](const DesktopState& entry) {
              return same_desktop(entry.desktop, attached_desktop_);
          });
    if (state == abandoned_.end()) {
        abandoned_.emplace_back();
        state = std::prev(abandoned_.end());
        state->desktop = attached_desktop_;
    }
    state->buttons |= held_buttons_;
    for (const HeldKey& key : held_keys_) {
        const bool present = std::any_of(state->keys.begin(), state->keys.end(),
            [&key](const HeldKey& kept) { return kept.legacy == key.legacy && kept.usage == key.usage; });
        if (!present) state->keys.push_back(key);
    }
    for (const auto& key : raw_held_keys_) state->raw_keys.push_back(key);
    for (size_t i = 0; i < touch_slots_.size(); ++i) {
        if (touch_slots_[i].used && !state->touch[i].used) state->touch[i] = touch_slots_[i];
    }
    if (pen_down_ && !state->pen_down) {
        state->pen_down = true;
        state->pen_x = pen_x_;
        state->pen_y = pen_y_;
        state->pen_pressure = pen_pressure_;
        state->pen_flags = pen_flags_;
        state->pen_tilt_x = pen_tilt_x_;
        state->pen_tilt_y = pen_tilt_y_;
    }
    if (fallback_pointer_ != FallbackPointer::None && state->fallback == FallbackPointer::None) {
        state->fallback = fallback_pointer_;
        state->fallback_contact = fallback_contact_;
    }
}

void InputInjector::recover_desktop_state(const std::string& name, bool stopped_retry) {
    if (name.empty()) return;
    const auto found = std::find_if(abandoned_.begin(), abandoned_.end(),
        [&name](const DesktopState& entry) { return same_desktop(entry.desktop, name); });
    if (found == abandoned_.end()) return;
    DesktopState state = std::move(*found);
    abandoned_.erase(found);
    // The live state is empty here (the previous desktop's was just set
    // aside), so the old state becomes this desktop's held state again.
    held_buttons_ = state.buttons;
    held_keys_ = std::move(state.keys);
    raw_held_keys_ = std::move(state.raw_keys);
    touch_slots_ = state.touch;
    pen_down_ = state.pen_down;
    pen_x_ = state.pen_x;
    pen_y_ = state.pen_y;
    pen_pressure_ = state.pen_pressure;
    pen_flags_ = state.pen_flags;
    pen_tilt_x_ = state.pen_tilt_x;
    pen_tilt_y_ = state.pen_tilt_y;
    fallback_pointer_ = state.fallback;
    fallback_contact_ = state.fallback_contact;
    // A release of its own: the item that triggered this follow keeps its
    // own side-effect accounting.
    const uint32_t count = operation_side_effect_count_;
    const bool succeeded = operation_side_effects_succeeded_;
    operation_side_effect_count_ = 0;
    operation_side_effects_succeeded_ = true;
    release_for_cleanup();
    const bool released = !has_held_input() && operation_side_effects_succeeded_ &&
        !side_effect_observer_failed_;
    operation_side_effect_count_ = count;
    operation_side_effects_succeeded_ = succeeded;
    // Whatever could not be lifted stays held on this desktop, where the
    // ordinary release paths retry it and the cleanup status reports it.
    if (released) {
        ++recovered_desktop_states_;
    } else if (stopped_retry && has_held_input()) {
        // This release was attempted only after stop(), so it did not get
        // stop's bounded retries. Keep its original desktop obligation for
        // a later retry; ordinary current-desktop failures stay unchanged.
        abandon_current_desktop_state();
        held_keys_.clear();
        raw_held_keys_.clear();
        held_buttons_ = 0;
        for (TouchSlot& slot : touch_slots_) slot = TouchSlot{};
        pen_down_ = false;
        fallback_pointer_ = FallbackPointer::None;
    }
}

InputCleanupStatus InputInjector::retry_abandoned_release() {
    std::lock_guard stop_lock(stop_mutex_);
    {
        std::lock_guard lock(stats_mutex_);
        // A running injector retries on its own thread. The original joined
        // owner may reconcile storage failures, without admitting new input.
        if (!cleanup_status_.thread_joined || cleanup_status_.complete()) {
            return cleanup_status_;
        }
    }
    try {
        // A fresh thread: the caller's own desktop must not change, and the
        // joined injection thread is gone. join() hands the injector's
        // thread-owned state over and back.
        std::thread worker(&InputInjector::retry_on_input_desktop, this);
        worker.join();
    } catch (const std::exception&) {
        // No thread, so nothing was attempted; the status is unchanged.
    }
    return cleanup_status();
}

void InputInjector::retry_on_input_desktop() {
    operation_side_effect_count_ = 0;
    operation_side_effects_succeeded_ = true;
    retirement_cleanup_ = true;
    try {
        std::string name;
        bool switched = false;
        // Only the name decides: this thread starts on the process desktop,
        // not on the one the injection thread last used.
        if (attach_input_desktop(name, switched)) {
            enter_desktop(name, false, true);
            if (has_held_input() || side_effect_observer_failed_) release_for_cleanup();
        }
    } catch (...) {
        side_effect_observer_failed_ = true;
        side_effect_state_unknown_ = ordinary_input_closed_ = true;
        ++cleanup_failed_release_attempts_;
    }
    publish_cleanup();
}

InputInjector::~InputInjector() {
    stop();
    if (destroy_pointer_device_ != nullptr && pen_device_ != nullptr) {
        destroy_pointer_device_(pen_device_);
        pen_device_ = nullptr;
    }
}

void InputInjector::submit(const InputEvent& event) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) {
            return;
        }
        if (queue_.size() >= 1024) {
            std::lock_guard<std::mutex> stats_lock(stats_mutex_);
            ++stats_.dropped;
            return;
        }
        Pending pending;
        pending.event = event;
        queue_.push_back(pending);
    }
    cv_.notify_one();
}

bool InputInjector::submit_and_wait(const InputEvent& event) {
    auto completion = std::make_shared<std::promise<bool>>();
    auto completed = completion->get_future();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) return false;
        if (queue_.size() >= 1024) {
            std::lock_guard<std::mutex> stats_lock(stats_mutex_);
            ++stats_.dropped;
            return false;
        }
        Pending pending;
        pending.event = event;
        pending.completion = std::move(completion);
        queue_.push_back(std::move(pending));
    }
    cv_.notify_one();
    return completed.get();
}

void InputInjector::submit_text(const std::string& text) {
    if (!valid_text_input(text)) {
        std::lock_guard<std::mutex> stats_lock(stats_mutex_);
        ++stats_.rejected;
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) {
            return;
        }
        if (queue_.size() >= 1024) {
            std::lock_guard<std::mutex> stats_lock(stats_mutex_);
            ++stats_.dropped;
            return;
        }
        Pending pending;
        pending.has_text = true;
        pending.text = text;
        queue_.push_back(pending);
    }
    cv_.notify_one();
}

void InputInjector::release_held() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) {
            return;
        }
        // A release barrier must survive saturation; discard unsent work,
        // then release everything that actually reached the desktop.
        if (queue_.size() >= 1024) {
            std::lock_guard<std::mutex> stats_lock(stats_mutex_);
            stats_.dropped += queue_.size();
            for (const Pending& pending : queue_) {
                if (pending.completion != nullptr)
                    pending.completion->set_value(false);
            }
            queue_.clear();
        }
        Pending pending;
        pending.release = true;
        queue_.push_back(pending);
        if (dry_run_ && release_trace_observer_) {
            release_trace_observer_("release_held_queued");
        }
    }
    cv_.notify_one();
}

void InputInjector::stop() {
    std::lock_guard stop_lock(stop_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Events already queued still get applied: an event that arrived just
        // before the disconnect is not stale, and dropping a ButtonUp here
        // would leave the click half-done.
        stopping_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    std::lock_guard stats_lock(stats_mutex_);
    cleanup_status_.thread_joined = true;
}

InputStats InputInjector::stats() const {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    return stats_;
}

InputCleanupStatus InputInjector::cleanup_status() const {
    std::lock_guard lock(stats_mutex_);
    return cleanup_status_;
}

bool InputInjector::has_held_input() const {
    return !held_keys_.empty() || !raw_held_keys_.empty() || held_buttons_ != 0 || pen_down_ ||
        fallback_pointer_ != FallbackPointer::None ||
        std::any_of(touch_slots_.begin(), touch_slots_.end(), [](const auto& slot) { return slot.used; });
}

void InputInjector::publish_cleanup() {
    InputCleanupStatus snapshot;
    snapshot.effects_known = !side_effect_observer_failed_ && !side_effect_state_unknown_;
    snapshot.held_keys = (std::max)(held_keys_.size(), raw_held_keys_.size());
    snapshot.held_buttons = held_buttons_;
    snapshot.touch_contacts = std::count_if(touch_slots_.begin(), touch_slots_.end(),
                                           [](const auto& slot) { return slot.used; });
    snapshot.pen_down = pen_down_;
    snapshot.fallback_pointer = fallback_pointer_ != FallbackPointer::None;
    snapshot.abandoned_desktop_states = abandoned_.size();
    snapshot.recovered_desktop_states = recovered_desktop_states_;
    snapshot.release_attempts = cleanup_release_attempts_;
    snapshot.failed_release_attempts = cleanup_failed_release_attempts_;
    std::lock_guard lock(stats_mutex_);
    // Only stop() publishes the join; a later retry must not hide it.
    snapshot.thread_joined = cleanup_status_.thread_joined;
    cleanup_status_ = snapshot;
}

void InputInjector::release_for_cleanup() {
    ++cleanup_release_attempts_;
    if (side_effect_observer_failed_) retirement_cleanup_ = ordinary_input_closed_ = true;
    if (retirement_cleanup_ && side_effect_observer_.recover_cleanup) {
        bool known = false;
        try { known = !side_effect_state_unknown_ && side_effect_observer_.recover_cleanup(side_effect_sequence_); } catch (...) {}
        if (!known) {
            side_effect_observer_failed_ = true;
            ++cleanup_failed_release_attempts_;
            return;
        }
        side_effect_observer_failed_ = false;
    }
    release_all();
    if (has_held_input() || !operation_side_effects_succeeded_ || side_effect_observer_failed_)
        ++cleanup_failed_release_attempts_;
}

void InputInjector::run() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        // While input waits on another desktop, look for the switch back even
        // when no event arrives, so it is released soon after the user returns.
        cv_.wait_for(lock, abandoned_.empty() ? std::chrono::seconds(10) : std::chrono::seconds(1),
                     [this] { return stopping_ || !queue_.empty(); });
        std::deque<Pending> batch;
        batch.swap(queue_);
        if (!batch.empty()) {
            // Apply outside the lock: SendInput can take milliseconds when
            // the desktop is busy, and submit() must stay non-blocking.
            lock.unlock();
            for (const Pending& pending : batch) {
                operation_side_effect_count_ = 0;
                operation_side_effects_succeeded_ = true;
                try {
                    follow_input_desktop_if_due();
                    if (pending.release) {
                        if (dry_run_ && release_trace_observer_) {
                            release_trace_observer_("release_all_begin");
                        }
                        release_for_cleanup();
                        if (dry_run_ && release_trace_observer_) {
                            release_trace_observer_("release_all_end");
                        }
                    } else if (ordinary_input_closed_) {
                        operation_side_effects_succeeded_ = false;
                    } else if (pending.has_text) {
                        apply_text(pending.text);
                    } else {
                        apply(pending.event);
                    }
                } catch (...) {
                    // Allocation or a test/provider callback can fail before
                    // or after an API attempt. Never strand submit_and_wait();
                    // the conservative choice is to stop further injection
                    // and let the external recovery owner retain prior intents.
                    operation_side_effects_succeeded_ = false;
                    side_effect_observer_failed_ = true;
                    side_effect_state_unknown_ = ordinary_input_closed_ = true;
                    if (pending.release) ++cleanup_failed_release_attempts_;
                }
                publish_cleanup();
                if (pending.completion != nullptr)
                    pending.completion->set_value(
                        operation_side_effect_count_ != 0 &&
                        operation_side_effects_succeeded_ &&
                        !side_effect_observer_failed_);
            }
            lock.lock();
        }
        lock.unlock();
        const auto now = std::chrono::steady_clock::now();
        std::vector<HeldKey> expired;
        for (const HeldKey& held : held_keys_) {
            if (now - held.last_down >= std::chrono::minutes(6)) expired.push_back(held);
        }
        for (const HeldKey& held : expired) {
            if (held.legacy) apply_legacy_key({KeyAction::Up, held.usage});
            else apply_key({KeyAction::Up, held.usage});
        }
        if (!abandoned_.empty()) {
            operation_side_effect_count_ = 0;
            operation_side_effects_succeeded_ = true;
            try {
                follow_input_desktop_if_due();
            } catch (...) {
                side_effect_observer_failed_ = true;
                side_effect_state_unknown_ = ordinary_input_closed_ = true;
                ++cleanup_failed_release_attempts_;
            }
        }
        publish_cleanup();
        lock.lock();
        if (stopping_ && queue_.empty()) {
            break;
        }
    }
    lock.unlock();
    // Ordinary admission stays closed. Reconcile only original owner evidence
    // and release on this injector's current desktop and owning thread.
    retirement_cleanup_ = ordinary_input_closed_ = true;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        operation_side_effect_count_ = 0;
        operation_side_effects_succeeded_ = true;
        try {
            release_for_cleanup();
        } catch (...) {
            side_effect_observer_failed_ = true;
            side_effect_state_unknown_ = true;
            ++cleanup_failed_release_attempts_;
        }
        publish_cleanup();
        if (!has_held_input() || side_effect_observer_failed_) break;
        if (attempt != 2) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void InputInjector::apply(const InputEvent& event) {
    // The native viewer filters AltGr's synthetic Ctrl by scan code. Folding
    // a Ctrl+RightAlt bitmap here would also destroy a real two-key chord.
    const uint16_t reported = event.modifiers & kModifierMask;
    if (event.kind == InputKind::Key) {
        const uint16_t own = modifier_bit_for_usage(event.key.hid_usage);
        if (own != 0) {
            // A modifier transition is applied by the reconciliation itself,
            // so it is injected once and cannot be pressed twice.
            const uint16_t target = event.key.action == KeyAction::Down
                                        ? static_cast<uint16_t>(reported | own)
                                        : static_cast<uint16_t>(reported & ~own);
            sync_modifiers(target);
            return;
        }
    } else if (event.kind == InputKind::LegacyKey) {
        const uint16_t own = modifier_bit_for_vk(event.legacy_key.virtual_key);
        if (own != 0) {
            const uint16_t target = event.legacy_key.action == KeyAction::Down
                                        ? static_cast<uint16_t>(reported | own)
                                        : static_cast<uint16_t>(reported & ~own);
            sync_modifiers(target, true);
            return;
        }
    }
    sync_modifiers(reported, event.kind == InputKind::LegacyKey);
    switch (event.kind) {
        case InputKind::Mouse:
            apply_mouse(event.mouse);
            break;
        case InputKind::Key: {
            // Like RustDesk Map, reconcile LEDs only for affected keys, then
            // restore the host's state. Never toggle locks during a Win/Alt
            // chord or mouse drag, and never synchronize a lock with itself.
            const uint16_t usage = event.key.hid_usage;
            uint16_t scan = 0;
            bool extended = false;
            uint16_t mask = 0;
            if (lock_bit_for_usage(usage) == 0 && usage != 0x28 && usage != 0x2B &&
                hid_to_scancode(usage, scan, extended)) {
                // Caps affects punctuation/digits on some layouts too.
                mask = kLockCaps;
                if ((usage >= 0x54 && usage <= 0x63) || usage == 0x67 || usage == 0x85) {
                    mask |= kLockNum;
                }
            }
            if (!dry_run_ && (mask != 0 || lock_bit_for_usage(usage) != 0)) {
                // Refresh for every affected key, including changes made by
                // someone at the host keyboard between remote events.
                locks_seeded_ = read_system_locks(host_locks_);
            }
            const uint16_t changed = sync_locks(event.modifiers, mask);
            apply_key(event.key);
            sync_locks(static_cast<uint16_t>(event.modifiers ^ changed), changed);
            break;
        }
        case InputKind::LegacyKey: {
            // The same lock reconciliation as Key, addressed by virtual key.
            // Caps and Num change the character a named key produces just as
            // they change a scan code's.
            const uint16_t vk = event.legacy_key.virtual_key;
            INPUT mapped{};
            uint16_t mask = 0;
            if (lock_bit_for_vk(vk) == 0 && make_legacy_keyboard_input(vk, true, mapped)) {
                mask = kLockCaps;
                if (keypad_virtual_key(vk)) mask |= kLockNum;
            }
            if (!dry_run_ && (mask != 0 || lock_bit_for_vk(vk) != 0)) {
                locks_seeded_ = read_system_locks(host_locks_);
            }
            const uint16_t changed = sync_locks(event.modifiers, mask);
            apply_legacy_key(event.legacy_key);
            sync_locks(static_cast<uint16_t>(event.modifiers ^ changed), changed);
            break;
        }
        case InputKind::Touch:
            apply_touch(event.touch);
            break;
        case InputKind::Pen:
            apply_pen(event.pen);
            break;
        case InputKind::Gesture:
            if (event.gesture.action == GestureAction::Zoom) {
                const uint16_t control = (reported & (kModifierLeftCtrl | kModifierRightCtrl))
                                             ? 0
                                             : kModifierLeftCtrl;
                sync_modifiers(static_cast<uint16_t>(reported | control));
                apply_mouse({MouseAction::Wheel, 0, 0, event.gesture.y});
                sync_modifiers(reported);
            } else {
                if (event.gesture.x) {
                    apply_mouse({MouseAction::WheelHorizontal, 0, event.gesture.x, 0});
                }
                if (event.gesture.y) {
                    apply_mouse({MouseAction::Wheel, 0, 0, event.gesture.y});
                }
            }
            break;
    }
}

bool InputInjector::lock_state(uint16_t bit) {
    if (!locks_seeded_) {
        locks_seeded_ = true;
        if (!dry_run_) {
            // A dry run must not read the real desktop either: SendInput never
            // flips it, so a model seeded at zero stays deterministic.
            locks_seeded_ = read_system_locks(host_locks_);
        }
    }
    return (host_locks_ & bit) != 0;
}

uint16_t InputInjector::sync_locks(uint16_t reported, uint16_t mask) {
    reported &= kLockStateMask;
    uint16_t changed = 0;
    const uint16_t bits[] = {kLockCaps, kLockNum, kLockScroll};
    for (uint16_t bit : bits) {
        if ((mask & bit) == 0 || ((reported & bit) != 0) == lock_state(bit) ||
            (!dry_run_ && !locks_seeded_)) {
            continue;
        }
        // A lock key is a toggle: one tap, with the release immediately after.
        // apply_key() flips host_locks_ on the press, so the loop's next event
        // sees the new state and does not tap again.
        KeyEvent tap;
        tap.hid_usage = lock_usage(bit);
        tap.action = KeyAction::Down;
        apply_key(tap);
        tap.action = KeyAction::Up;
        apply_key(tap);
        if (((reported & bit) != 0) == lock_state(bit)) changed |= bit;
        std::lock_guard<std::mutex> lock(stats_mutex_);
        ++stats_.lock_toggles;
    }
    return changed;
}

void InputInjector::sync_modifiers(uint16_t reported, bool legacy) {
    if (!legacy && (reported & kModifierRightAlt) != 0 &&
        (reported & (kModifierLeftCtrl | kModifierRightCtrl)) == 0 &&
        !keyboard_ime_open() &&
        layout_uses_altgr(keyboard_layout())) {
        // Windows layouts expose AltGr characters through Ctrl+RightAlt.
        // The viewer filters AltGr's synthetic Ctrl, so recreate it only for
        // layouts that actually define a Ctrl+Alt character layer.
        reported |= kModifierLeftCtrl;
    }
    const auto bit_for = [](const HeldKey& key) {
        return key.legacy ? modifier_bit_for_vk(key.usage)
                          : modifier_bit_for_usage(key.usage);
    };
    uint16_t held = 0;
    for (const HeldKey& key : held_keys_) {
        held |= bit_for(key);
    }

    const uint16_t lift = held & ~reported;
    if (lift != 0) {
        // Reverse press order, like release_all: lifting a chord in the order
        // it went down keeps intermediate states sensible.
        std::vector<HeldKey> lifted;
        for (auto it = held_keys_.rbegin(); it != held_keys_.rend(); ++it) {
            if (lift & bit_for(*it)) lifted.push_back(*it);
        }
        for (const HeldKey& key : lifted) {
            if (key.legacy) apply_legacy_key({KeyAction::Up, key.usage});
            else apply_key({KeyAction::Up, key.usage});
        }
    }

    const uint16_t press = reported & ~held;
    for (uint16_t bit = kModifierLeftCtrl; bit <= kModifierRightGui;
         bit = static_cast<uint16_t>(bit << 1)) {
        if (press & bit) {
            if (legacy) apply_legacy_key({KeyAction::Down, modifier_vk(bit)});
            else apply_key({KeyAction::Down, modifier_usage(bit)});
        }
    }
}

void InputInjector::apply_mouse(const MouseEvent& event) {
    INPUT input{};
    input.type = INPUT_MOUSE;
    bool posted = false;

    switch (event.action) {
        case MouseAction::Move: {
            int32_t dx = 0;
            int32_t dy = 0;
            const int32_t left = GetSystemMetrics(SM_XVIRTUALSCREEN);
            const int32_t top = GetSystemMetrics(SM_YVIRTUALSCREEN);
            if (!to_absolute(event.x, left, GetSystemMetrics(SM_CXVIRTUALSCREEN), dx) ||
                !to_absolute(event.y, top, GetSystemMetrics(SM_CYVIRTUALSCREEN), dy)) {
                break;
            }
            input.mi.dx = dx;
            input.mi.dy = dy;
            input.mi.dwFlags =
                MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
            posted = true;
            break;
        }
        case MouseAction::MoveRelative:
            input.mi.dx = event.x;
            input.mi.dy = event.y;
            input.mi.dwFlags = MOUSEEVENTF_MOVE;
            posted = true;
            break;
        case MouseAction::ButtonDown:
        case MouseAction::ButtonUp: {
            const uint16_t pressed = static_cast<uint16_t>(event.buttons & 0x1Fu);
            if (pressed == 0) {
                break;
            }
            const bool down = event.action == MouseAction::ButtonDown;
            UINT applied = 0;
            UINT failed = 0;
            const auto send_button = [&](DWORD flags, DWORD data) {
                INPUT button{};
                button.type = INPUT_MOUSE;
                button.mi.dwFlags = flags;
                button.mi.mouseData = data;
                const bool succeeded = send(button) == 1;
                if (succeeded) {
                    ++applied;
                } else {
                    ++failed;
                }
                return succeeded;
            };
            // One INPUT carries one flag, so a mask with several bits needs
            // one call per bit. This matters for Back+Forward: sending a
            // single XBUTTON left the other button down until release_all().
            const uint16_t primary =
                static_cast<uint16_t>(pressed & ~(kMouseBack | kMouseForward));
            if (primary != 0) {
                if (send_button(mouse_flag(event.action, primary), 0)) {
                    if (down) {
                        held_buttons_ |= primary;
                    } else {
                        held_buttons_ &= static_cast<uint16_t>(~primary);
                    }
                }
            }
            for (const uint16_t bit :
                 {static_cast<uint16_t>(kMouseBack), static_cast<uint16_t>(kMouseForward)}) {
                if ((pressed & bit) == 0) {
                    continue;
                }
                if (send_button(down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP,
                                bit == kMouseBack ? XBUTTON1 : XBUTTON2)) {
                    if (down) {
                        held_buttons_ |= bit;
                    } else {
                        held_buttons_ &= static_cast<uint16_t>(~bit);
                    }
                }
            }
            std::lock_guard<std::mutex> lock(stats_mutex_);
            stats_.applied += applied;
            stats_.failed += failed;
            return;
        }
        case MouseAction::Wheel:
            input.mi.mouseData = static_cast<DWORD>(event.y);
            input.mi.dwFlags = MOUSEEVENTF_WHEEL;
            posted = true;
            break;
        case MouseAction::WheelHorizontal:
            input.mi.mouseData = static_cast<DWORD>(event.x);
            input.mi.dwFlags = MOUSEEVENTF_HWHEEL;
            posted = true;
            break;
    }

    if (!posted) {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        ++stats_.rejected;
        return;
    }
    const UINT inserted = send(input);
    std::lock_guard<std::mutex> lock(stats_mutex_);
    if (inserted == 1) {
        ++stats_.applied;
    } else {
        ++stats_.failed;
    }
}

bool InputInjector::ensure_touch_available() {
    if (touch_state_ == DeviceState::Unknown) {
        if (dry_run_) {
            // A dry run must not touch the OS; it still exercises the frame
            // builder and the contact bookkeeping below.
            touch_state_ = DeviceState::Ready;
        } else if (InitializeTouchInjection(kMaxTouchContacts, TOUCH_FEEDBACK_NONE)) {
            touch_state_ = DeviceState::Ready;
        } else {
            touch_state_ = DeviceState::Unavailable;
        }
    }
    return touch_state_ == DeviceState::Ready;
}

void InputInjector::apply_touch(const TouchEvent& event) {
    if (event.contact >= kMaxTouchContacts) {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        ++stats_.rejected;
        return;
    }
    if (!ensure_touch_available()) {
        apply_touch_fallback(event);
        return;
    }

    const auto previous_slots = touch_slots_;
    TouchSlot& slot = touch_slots_[event.contact];
    TouchAction action = event.action;
    bool deactivate = false;
    int32_t left = 0;
    int32_t top = 0;
    int32_t width = 0;
    int32_t height = 0;
    switch (action) {
        case TouchAction::Down:
        case TouchAction::Move:
            if (!virtual_screen_rect(left, top, width, height)) {
                std::lock_guard<std::mutex> lock(stats_mutex_);
                ++stats_.rejected;
                return;
            }
            if (!slot.used) {
                // A Move without a Down (a lost frame, or the viewer joined
                // mid-gesture) opens the contact instead of being rejected:
                // the OS never sees an UPDATE for a pointer it does not know.
                action = TouchAction::Down;
                slot.used = true;
            }
            slot.x = std::clamp(event.x, left, left + width - 1);
            slot.y = std::clamp(event.y, top, top + height - 1);
            slot.pressure = std::min<uint16_t>(event.pressure, 1024);
            break;
        case TouchAction::Up:
        case TouchAction::Cancel:
            if (!slot.used) {
                return;
            }
            // The last frame carrying this contact must repeat the position
            // of its previous UPDATE, so the lift uses the stored point.
            deactivate = true;
            break;
    }

    std::vector<POINTER_TOUCH_INFO> contacts;
    contacts.reserve(kMaxTouchContacts);
    for (size_t i = 0; i < touch_slots_.size(); ++i) {
        const TouchSlot& current = touch_slots_[i];
        if (!current.used) {
            continue;
        }
        POINTER_TOUCH_INFO info{};
        info.pointerInfo.pointerType = PT_TOUCH;
        info.pointerInfo.pointerId = static_cast<UINT32>(i);
        info.pointerInfo.ptPixelLocation.x = current.x;
        info.pointerInfo.ptPixelLocation.y = current.y;
        if (i == event.contact) {
            switch (action) {
                case TouchAction::Down:
                    info.pointerInfo.pointerFlags =
                        POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
                    break;
                case TouchAction::Move:
                    info.pointerInfo.pointerFlags =
                        POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
                    break;
                case TouchAction::Up:
                    info.pointerInfo.pointerFlags = POINTER_FLAG_UP;
                    break;
                case TouchAction::Cancel:
                    info.pointerInfo.pointerFlags = POINTER_FLAG_UP | POINTER_FLAG_CANCELED;
                    break;
            }
        } else {
            // Every frame InjectTouchInput takes must describe all contacts
            // still on the desktop, not just the one that changed.
            info.pointerInfo.pointerFlags =
                POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        }
        if (current.pressure > 0) {
            info.touchMask = TOUCH_MASK_PRESSURE;
            info.pressure = current.pressure;
        }
        contacts.push_back(info);
    }

    if (contacts.empty()) {
        touch_slots_ = previous_slots;
        std::lock_guard<std::mutex> lock(stats_mutex_);
        ++stats_.rejected;
        operation_side_effects_succeeded_ = false;
        return;
    }

    InputSideEffectIntent intent;
    intent.api = InputSideEffectApi::InjectTouchInput;
    intent.touch_contacts = contacts;
    uint32_t api_result = 0;
    uint32_t api_error = ERROR_SUCCESS;
    // Every actual retry has its own durable API boundary and exact return.
    // A later successful retry may finish the logical frame, but cannot erase
    // an earlier return or authorize a retry after its result failed to save.
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        if (!prepare_side_effect(intent)) {
            touch_slots_ = previous_slots;
            std::lock_guard<std::mutex> lock(stats_mutex_);
            ++stats_.failed;
            return;
        }
        if (dry_run_) {
            try {
                const DryRunInputApiResult simulated = dry_run_api_result_provider_
                    ? dry_run_api_result_provider_(intent)
                    : DryRunInputApiResult{1u, ERROR_SUCCESS};
                api_result = simulated.return_value != 0 ? 1u : 0u;
                api_error = simulated.last_error;
            } catch (...) {
                side_effect_observer_failed_ = true;
                side_effect_state_unknown_ = ordinary_input_closed_ = true;
                operation_side_effects_succeeded_ = false;
                return;
            }
        } else {
            SetLastError(ERROR_SUCCESS);
            api_result = InjectTouchInput(static_cast<UINT32>(contacts.size()), contacts.data()) != 0 ? 1u : 0u;
            api_error = api_result ? ERROR_SUCCESS : GetLastError();
        }
        const bool previous_success = operation_side_effects_succeeded_;
        complete_side_effect(intent, api_result, api_error, api_result != 0);
        if (api_result || api_error != ERROR_NOT_READY || attempt == 2 || side_effect_observer_failed_) break;
        operation_side_effects_succeeded_ = previous_success;
        Sleep(1);
    }
    const bool ok = api_result != 0;
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        if (ok) {
            ++stats_.applied;
        } else {
            ++stats_.failed;
        }
    }
    if (!ok) {
        if (api_error == ERROR_INVALID_PARAMETER) {
            // InjectTouchInput documents that an invalid frame cancels all
            // active contacts. Other failures (notably ERROR_NOT_READY) do
            // not justify forgetting the previously accepted contact set.
            for (TouchSlot& current : touch_slots_) {
                current = TouchSlot{};
            }
        } else {
            touch_slots_ = previous_slots;
        }
        return;
    }
    if (deactivate) {
        slot.used = false;
    }
}

bool InputInjector::ensure_pen_available() {
    if (pen_state_ == DeviceState::Unknown) {
        if (dry_run_) {
            pen_state_ = DeviceState::Ready;
        } else {
            HMODULE user32 = GetModuleHandleW(L"user32.dll");
            if (user32 != nullptr) {
                create_pointer_device_ = reinterpret_cast<CreatePointerDeviceFn>(
                    GetProcAddress(user32, "CreateSyntheticPointerDevice"));
                inject_pointer_input_ = reinterpret_cast<InjectPointerInputFn>(
                    GetProcAddress(user32, "InjectSyntheticPointerInput"));
                destroy_pointer_device_ = reinterpret_cast<DestroyPointerDeviceFn>(
                    GetProcAddress(user32, "DestroySyntheticPointerDevice"));
            }
            if (create_pointer_device_ != nullptr && inject_pointer_input_ != nullptr &&
                destroy_pointer_device_ != nullptr) {
                pen_device_ =
                    create_pointer_device_(PT_PEN, 1, POINTER_FEEDBACK_DEFAULT);
            }
            pen_state_ = pen_device_ != nullptr ? DeviceState::Ready : DeviceState::Unavailable;
        }
    }
    return pen_state_ == DeviceState::Ready;
}

void InputInjector::apply_pen(const PenEvent& event) {
    if (!ensure_pen_available()) {
        apply_pen_fallback(event);
        return;
    }

    const bool previous_pen_down = pen_down_;
    const int32_t previous_pen_x = pen_x_;
    const int32_t previous_pen_y = pen_y_;
    const uint16_t previous_pen_pressure = pen_pressure_;
    const uint8_t previous_pen_flags = pen_flags_;
    const int16_t previous_pen_tilt_x = pen_tilt_x_;
    const int16_t previous_pen_tilt_y = pen_tilt_y_;
    TouchAction action = event.action;
    bool deactivate = false;
    int32_t left = 0;
    int32_t top = 0;
    int32_t width = 0;
    int32_t height = 0;
    switch (action) {
        case TouchAction::Down:
        case TouchAction::Move:
            if (!virtual_screen_rect(left, top, width, height)) {
                std::lock_guard<std::mutex> lock(stats_mutex_);
                ++stats_.rejected;
                return;
            }
            if (!pen_down_) {
                action = TouchAction::Down;
                pen_down_ = true;
            }
            pen_x_ = std::clamp(event.x, left, left + width - 1);
            pen_y_ = std::clamp(event.y, top, top + height - 1);
            pen_pressure_ = std::min<uint16_t>(event.pressure, 1024);
            pen_flags_ = event.flags;
            pen_tilt_x_ = event.tilt_x;
            pen_tilt_y_ = event.tilt_y;
            break;
        case TouchAction::Up:
        case TouchAction::Cancel:
            if (!pen_down_) {
                return;
            }
            deactivate = true;
            break;
    }

    // Synthetic pointer coordinates are relative to the virtual-screen
    // origin, unlike touch injection, which takes desktop coordinates.
    if (!virtual_screen_rect(left, top, width, height)) {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        ++stats_.rejected;
        return;
    }
    POINTER_TYPE_INFO info{};
    info.type = PT_PEN;
    info.penInfo.pointerInfo.pointerType = PT_PEN;
    info.penInfo.pointerInfo.pointerId = 0;
    info.penInfo.pointerInfo.ptPixelLocation.x = pen_x_ - left;
    info.penInfo.pointerInfo.ptPixelLocation.y = pen_y_ - top;
    switch (action) {
        case TouchAction::Down:
            info.penInfo.pointerInfo.pointerFlags =
                POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
            break;
        case TouchAction::Move:
            info.penInfo.pointerInfo.pointerFlags =
                POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
            break;
        case TouchAction::Up:
            info.penInfo.pointerInfo.pointerFlags = POINTER_FLAG_UP;
            break;
        case TouchAction::Cancel:
            info.penInfo.pointerInfo.pointerFlags = POINTER_FLAG_UP | POINTER_FLAG_CANCELED;
            break;
    }
    info.penInfo.penFlags = pen_flags_ & (PEN_FLAG_BARREL | PEN_FLAG_INVERTED | PEN_FLAG_ERASER);
    if (pen_pressure_ > 0) {
        info.penInfo.penMask |= PEN_MASK_PRESSURE;
        info.penInfo.pressure = pen_pressure_;
    }
    if (pen_tilt_x_ != 0) {
        info.penInfo.penMask |= PEN_MASK_TILT_X;
        info.penInfo.tiltX = pen_tilt_x_;
    }
    if (pen_tilt_y_ != 0) {
        info.penInfo.penMask |= PEN_MASK_TILT_Y;
        info.penInfo.tiltY = pen_tilt_y_;
    }

    InputSideEffectIntent intent;
    intent.api = InputSideEffectApi::InjectSyntheticPointerInput;
    intent.pointer_inputs.push_back(info);
    if (!prepare_side_effect(intent)) {
        pen_down_ = previous_pen_down;
        pen_x_ = previous_pen_x;
        pen_y_ = previous_pen_y;
        pen_pressure_ = previous_pen_pressure;
        pen_flags_ = previous_pen_flags;
        pen_tilt_x_ = previous_pen_tilt_x;
        pen_tilt_y_ = previous_pen_tilt_y;
        std::lock_guard<std::mutex> lock(stats_mutex_);
        ++stats_.failed;
        return;
    }

    uint32_t api_result = 0;
    uint32_t api_error = ERROR_SUCCESS;
    if (dry_run_) {
        try {
            const DryRunInputApiResult simulated = dry_run_api_result_provider_
                ? dry_run_api_result_provider_(intent)
                : DryRunInputApiResult{1u, ERROR_SUCCESS};
            api_result = simulated.return_value != 0 ? 1u : 0u;
            api_error = simulated.last_error;
        } catch (...) {
            side_effect_observer_failed_ = true;
            side_effect_state_unknown_ = ordinary_input_closed_ = true;
            operation_side_effects_succeeded_ = false;
            return;
        }
    } else {
        SetLastError(ERROR_SUCCESS);
        api_result = inject_pointer_input_(pen_device_, &info, 1) != 0 ? 1u : 0u;
        if (api_result == 0) api_error = GetLastError();
    }
    const bool ok = api_result != 0;
    complete_side_effect(intent, api_result, api_error, ok);
    {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        if (ok) {
            ++stats_.applied;
        } else {
            ++stats_.failed;
        }
    }
    if (!ok) {
        pen_down_ = previous_pen_down;
        pen_x_ = previous_pen_x;
        pen_y_ = previous_pen_y;
        pen_pressure_ = previous_pen_pressure;
        pen_flags_ = previous_pen_flags;
        pen_tilt_x_ = previous_pen_tilt_x;
        pen_tilt_y_ = previous_pen_tilt_y;
    } else if (deactivate) {
        pen_down_ = false;
    }
}

void InputInjector::apply_touch_fallback(const TouchEvent& event) {
    switch (event.action) {
        case TouchAction::Down:
        case TouchAction::Move: {
            bool begin = false;
            if (fallback_pointer_ == FallbackPointer::None) {
                fallback_pointer_ = FallbackPointer::Touch;
                fallback_contact_ = event.contact;
                begin = true;
            } else if (fallback_pointer_ != FallbackPointer::Touch ||
                       fallback_contact_ != event.contact) {
                // One emulated pointer is all the mouse can express; extra
                // contacts are ignored until this one lifts.
                return;
            }
            MouseEvent move;
            move.action = MouseAction::Move;
            move.x = event.x;
            move.y = event.y;
            apply_mouse(move);
            if (begin) {
                MouseEvent down;
                down.action = MouseAction::ButtonDown;
                down.buttons = kMouseLeft;
                apply_mouse(down);
            }
            return;
        }
        case TouchAction::Up:
        case TouchAction::Cancel:
            if (fallback_pointer_ == FallbackPointer::Touch &&
                fallback_contact_ == event.contact) {
                release_fallback_pointer();
            }
            return;
    }
}

void InputInjector::apply_pen_fallback(const PenEvent& event) {
    switch (event.action) {
        case TouchAction::Down:
        case TouchAction::Move: {
            bool begin = false;
            if (fallback_pointer_ == FallbackPointer::None) {
                fallback_pointer_ = FallbackPointer::Pen;
                begin = true;
            } else if (fallback_pointer_ != FallbackPointer::Pen) {
                return;
            }
            MouseEvent move;
            move.action = MouseAction::Move;
            move.x = event.x;
            move.y = event.y;
            apply_mouse(move);
            if (begin) {
                MouseEvent down;
                down.action = MouseAction::ButtonDown;
                down.buttons = kMouseLeft;
                apply_mouse(down);
            }
            return;
        }
        case TouchAction::Up:
        case TouchAction::Cancel:
            if (fallback_pointer_ == FallbackPointer::Pen) {
                release_fallback_pointer();
            }
            return;
    }
}

void InputInjector::release_fallback_pointer() {
    if (fallback_pointer_ == FallbackPointer::None) {
        return;
    }
    MouseEvent up;
    up.action = MouseAction::ButtonUp;
    up.buttons = kMouseLeft;
    apply_mouse(up);
    if ((held_buttons_ & kMouseLeft) == 0) {
        fallback_pointer_ = FallbackPointer::None;
    }
}

void InputInjector::release_touch_contacts() {
    for (size_t i = 0; i < touch_slots_.size(); ++i) {
        if (!touch_slots_[i].used) {
            continue;
        }
        TouchEvent cancel;
        cancel.action = TouchAction::Cancel;
        cancel.contact = static_cast<uint8_t>(i);
        apply_touch(cancel);
    }
}

void InputInjector::release_pen() {
    if (pen_down_) {
        PenEvent cancel;
        cancel.action = TouchAction::Cancel;
        apply_pen(cancel);
    } else if (fallback_pointer_ == FallbackPointer::Pen) {
        release_fallback_pointer();
    }
}

void InputInjector::apply_key(const KeyEvent& event) {
    INPUT input{};
    const bool pressed = event.action == KeyAction::Down;
    const auto matches = [&event](const HeldKey& held) {
        // A HID usage and a virtual key can share the same number. A lock-state
        // tap must not hijack a legacy-held key (or release it on its way up).
        return !held.legacy && held.usage == event.hid_usage;
    };
    const auto found = std::find_if(held_keys_.begin(), held_keys_.end(), matches);
    WORD virtual_key = found == held_keys_.end() ? 0 : found->virtual_key;
    bool scan_code = found != held_keys_.end() && found->scan_code;
    bool valid = false;
    if (found != held_keys_.end()) {
        valid = scan_code ? make_scancode_input(event.hid_usage, pressed, input)
                          : make_hid_input_with_virtual_key(event.hid_usage, virtual_key,
                                                            pressed, input);
    } else if (keyboard_ime_open()) {
        scan_code = true;
        valid = make_scancode_input(event.hid_usage, pressed, input);
    } else {
        valid = hid_usage_to_virtual_key(event.hid_usage, keyboard_layout(), virtual_key) &&
                make_hid_input_with_virtual_key(event.hid_usage, virtual_key,
                                                pressed, input);
    }
    if (!valid) {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        ++stats_.rejected;
        return;
    }
    const UINT inserted = send(input);
    if (inserted != 1) {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        ++stats_.failed;
        return;
    }
    if (pressed) {
        // Auto-repeat arrives as repeated Downs. Only the first press belongs
        // in the held set; otherwise a single Up would leave the key stuck.
        if (found == held_keys_.end()) {
            held_keys_.push_back(
                HeldKey{event.hid_usage, false, virtual_key, scan_code,
                        std::chrono::steady_clock::now()});
            // Whether the tap came from the peer or from sync_locks(), the
            // host's lock state just changed under us.
            if (const uint16_t lock = lock_bit_for_usage(event.hid_usage); lock != 0) {
                host_locks_ ^= lock;
            }
        } else {
            found->last_down = std::chrono::steady_clock::now();
        }
    } else if (found != held_keys_.end()) {
        held_keys_.erase(found);
    }

    std::lock_guard<std::mutex> lock(stats_mutex_);
    ++stats_.applied;
}

void InputInjector::apply_legacy_key(const LegacyKeyEvent& event) {
    INPUT input{};
    const bool pressed = event.action == KeyAction::Down;
    if (!make_legacy_keyboard_input(event.virtual_key, pressed, input)) {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        ++stats_.rejected;
        return;
    }

    const auto matches = [&event](const HeldKey& held) {
        return held.legacy && held.usage == event.virtual_key;
    };
    const auto found = std::find_if(held_keys_.begin(), held_keys_.end(), matches);
    const UINT inserted = send(input);
    if (inserted != 1) {
        std::lock_guard<std::mutex> lock(stats_mutex_);
        ++stats_.failed;
        return;
    }
    if (pressed) {
        if (found == held_keys_.end()) {
            held_keys_.push_back(
                HeldKey{event.virtual_key, true, event.virtual_key, false,
                        std::chrono::steady_clock::now()});
            if (const uint16_t lock = lock_bit_for_vk(event.virtual_key); lock != 0) {
                host_locks_ ^= lock;
            }
        } else {
            found->last_down = std::chrono::steady_clock::now();
        }
    } else if (found != held_keys_.end()) {
        held_keys_.erase(found);
    }

    std::lock_guard<std::mutex> lock(stats_mutex_);
    ++stats_.applied;
}

void InputInjector::apply_text(const std::string& text) {
    // Text arrived through valid_text_input(), so the UTF-8 needs no repair
    // here. Counting is per code point, not per SendInput call: a surrogate
    // pair is one character to the user even though it takes four inputs.
    const auto tap_virtual_key = [this](WORD vk) {
        INPUT down{};
        down.type = INPUT_KEYBOARD;
        down.ki.wVk = vk;
        INPUT up = down;
        up.ki.dwFlags = KEYEVENTF_KEYUP;
        return send(down) == 1 && send(up) == 1;
    };
    const auto type_code_point = [this](uint32_t code_point) {
        uint16_t units[2];
        int count = 1;
        if (code_point <= 0xFFFF) {
            units[0] = static_cast<uint16_t>(code_point);
        } else {
            const uint32_t rest = code_point - 0x10000;
            units[0] = static_cast<uint16_t>(0xD800 + (rest >> 10));
            units[1] = static_cast<uint16_t>(0xDC00 + (rest & 0x3FF));
            count = 2;
        }
        bool ok = true;
        for (int i = 0; i < count; ++i) {
            INPUT down{};
            down.type = INPUT_KEYBOARD;
            down.ki.wScan = units[i];
            down.ki.dwFlags = KEYEVENTF_UNICODE;
            INPUT up = down;
            up.ki.dwFlags |= KEYEVENTF_KEYUP;
            if (send(down) != 1 || send(up) != 1) {
                ok = false;
            }
        }
        return ok;
    };

    size_t applied = 0;
    size_t failed = 0;
    size_t i = 0;
    while (i < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[i]);
        uint32_t code_point = 0;
        size_t length = 1;
        if (lead < 0x80) {
            code_point = lead;
        } else if ((lead & 0xE0) == 0xC0) {
            code_point = lead & 0x1Fu;
            length = 2;
        } else if ((lead & 0xF0) == 0xE0) {
            code_point = lead & 0x0Fu;
            length = 3;
        } else {
            code_point = lead & 0x07u;
            length = 4;
        }
        for (size_t j = 1; j < length; ++j) {
            code_point = (code_point << 6) |
                         (static_cast<unsigned char>(text[i + j]) & 0x3Fu);
        }
        i += length;

        bool ok = true;
        if (code_point == '\r') {
            // Viewers send CRLF pairs; Return goes out once, on the '\n'.
            continue;
        } else if (code_point == '\n') {
            ok = tap_virtual_key(VK_RETURN);
        } else if (code_point == '\t') {
            ok = tap_virtual_key(VK_TAB);
        } else {
            ok = type_code_point(code_point);
        }
        if (ok) {
            ++applied;
        } else {
            ++failed;
        }
    }

    std::lock_guard<std::mutex> lock(stats_mutex_);
    stats_.applied += applied;
    stats_.failed += failed;
}

void InputInjector::release_all() {
    // Buttons first: releasing a key mid-drag would still leave the drag on.
    const uint16_t buttons = held_buttons_;
    const MouseButtonBit order[] = {kMouseLeft, kMouseRight, kMouseMiddle, kMouseBack,
                                    kMouseForward};
    for (MouseButtonBit bit : order) {
        if (buttons & bit) {
            MouseEvent release;
            release.action = MouseAction::ButtonUp;
            release.buttons = static_cast<uint16_t>(bit);
            apply_mouse(release);
        }
    }
    // Contacts and the emulated pointer are drags too: lift them before the
    // keys so a gesture cannot stay active behind a released modifier.
    release_touch_contacts();
    release_pen();
    // Catches a mouse-emulated contact when injection never started.
    release_fallback_pointer();
    while (!held_keys_.empty()) {
        const HeldKey held = held_keys_.back();
        INPUT input{};
        if (!(held.legacy ? make_legacy_keyboard_input(held.usage, false, input)
                          : (held.scan_code
                                 ? make_scancode_input(held.usage, false, input)
                                 : make_hid_input_with_virtual_key(held.usage,
                                       held.virtual_key, false, input)))) {
            std::lock_guard<std::mutex> lock(stats_mutex_);
            ++stats_.rejected;
            break;
        }
        const UINT inserted = send(input);
        {
            std::lock_guard<std::mutex> lock(stats_mutex_);
            if (inserted == 1) {
                ++stats_.applied;
            } else {
                ++stats_.failed;
            }
        }
        if (inserted != 1) break;
        held_keys_.pop_back();
    }
    // Unicode, Tab/Return taps and any accepted down whose higher-level
    // bookkeeping could not finish still have their exact original payload.
    if (!held_keys_.empty()) return;
    while (!raw_held_keys_.empty()) {
        INPUT up = raw_held_keys_.back();
        up.ki.dwFlags |= KEYEVENTF_KEYUP;
        if (send(up) != 1) break;
    }
}

}  // namespace chast
