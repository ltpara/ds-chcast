#include "keyboard_capture.h"
#include "local_text_input.h"
#include <imm.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {
int failures = 0;
void check(bool ok, const char* message) {
    if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
}

chast::InputEvent input_key(uint16_t usage, bool down, uint16_t modifiers = 0) {
    chast::InputEvent event;
    event.kind = chast::InputKind::Key;
    event.key = {down ? chast::KeyAction::Down : chast::KeyAction::Up, usage};
    event.modifiers = modifiers;
    return event;
}

bool is_key(const INPUT& input, WORD scan, bool down, bool extended = false) {
    const bool mapped_virtual_key = input.ki.wVk != 0 &&
        (input.ki.dwFlags & KEYEVENTF_SCANCODE) == 0;
    const bool raw_scan_code = input.ki.wVk == 0 &&
        (input.ki.dwFlags & KEYEVENTF_SCANCODE) != 0;
    return input.type == INPUT_KEYBOARD && (mapped_virtual_key || raw_scan_code) &&
        input.ki.wScan == scan &&
        ((input.ki.dwFlags & KEYEVENTF_KEYUP) == 0) == down &&
        ((input.ki.dwFlags & KEYEVENTF_EXTENDEDKEY) != 0) == extended;
}

bool is_virtual_key(const INPUT& input, WORD vk, bool down, bool extended = false) {
    return input.type == INPUT_KEYBOARD && input.ki.wVk == vk &&
        (input.ki.dwFlags & KEYEVENTF_SCANCODE) == 0 &&
        ((input.ki.dwFlags & KEYEVENTF_KEYUP) == 0) == down &&
        ((input.ki.dwFlags & KEYEVENTF_EXTENDEDKEY) != 0) == extended &&
        input.ki.dwExtraInfo == chast::kInputInjectionTag;
}

chast::InputEvent legacy_key(uint16_t vk, bool down, uint16_t modifiers = 0) {
    chast::InputEvent event;
    event.kind = chast::InputKind::LegacyKey;
    event.legacy_key = {down ? chast::KeyAction::Down : chast::KeyAction::Up, vk};
    event.modifiers = modifiers;
    return event;
}

chast::InputEvent touch_event(chast::TouchAction action) {
    chast::InputEvent event;
    event.kind = chast::InputKind::Touch;
    event.touch.action = action;
    event.touch.contact = 2;
    event.touch.x = 100;
    event.touch.y = 120;
    event.touch.pressure = 512;
    return event;
}

chast::InputEvent pen_event(chast::TouchAction action) {
    chast::InputEvent event;
    event.kind = chast::InputKind::Pen;
    event.pen.action = action;
    event.pen.x = 100;
    event.pen.y = 120;
    event.pen.pressure = 512;
    return event;
}

chast::InputEvent mouse_move() {
    chast::InputEvent event;
    event.kind = chast::InputKind::Mouse;
    event.mouse.action = chast::MouseAction::Move;
    event.mouse.x = 10;
    event.mouse.y = 10;
    return event;
}

// A dry-run desktop the tests switch between, and every OS call the injector
// prepared, with the desktop it was attached to at that moment.
struct DesktopFixture {
    std::mutex mutex;
    std::string desktop = "Default";
    struct Call { std::string desktop; bool key_up = false; bool button_up = false; };
    std::vector<Call> calls;
    bool fail_key_up = false;

    void set(const std::string& name) { std::lock_guard lock(mutex); desktop = name; }
    std::string current() { std::lock_guard lock(mutex); return desktop; }
    size_t releases_on(const std::string& name) {
        std::lock_guard lock(mutex);
        return static_cast<size_t>(std::count_if(calls.begin(), calls.end(), [&](const Call& call) {
            return (call.key_up || call.button_up) && call.desktop == name;
        }));
    }
    chast::InputSideEffectObserver observer() {
        chast::InputSideEffectObserver result;
        result.prepare = [this](const chast::InputSideEffectIntent& intent) {
            Call call;
            call.desktop = intent.input_desktop_name;
            for (const INPUT& input : intent.inputs) {
                if (input.type == INPUT_KEYBOARD) call.key_up |= (input.ki.dwFlags & KEYEVENTF_KEYUP) != 0;
                if (input.type == INPUT_MOUSE) call.button_up |= (input.mi.dwFlags & MOUSEEVENTF_LEFTUP) != 0;
            }
            std::lock_guard lock(mutex);
            calls.push_back(call);
            return true;
        };
        result.complete = [](const chast::InputSideEffectResult&) { return true; };
        return result;
    }
    chast::DryRunInputApiResultProvider api() {
        return [this](const chast::InputSideEffectIntent& intent) {
            std::lock_guard lock(mutex);
            for (const INPUT& input : intent.inputs) {
                if (fail_key_up && input.type == INPUT_KEYBOARD && (input.ki.dwFlags & KEYEVENTF_KEYUP) != 0)
                    return chast::DryRunInputApiResult{0u, ERROR_ACCESS_DENIED};
            }
            return chast::DryRunInputApiResult{1u, ERROR_SUCCESS};
        };
    }
};

template <typename Predicate>
bool wait_until(Predicate predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return predicate();
}

// A UAC prompt or the lock screen while a key or button is held: the held
// state is left on the old desktop and may only be lifted there. It must keep
// cleanup incomplete while away, then heal once input is back on that desktop,
// whether the injector still runs or was already stopped.
void desktop_switch_recovery(const std::function<HKL()>& layout) {
    std::string error;
    // The follow is rate limited to one look per 250 ms.
    const auto next_look = [] { std::this_thread::sleep_for(std::chrono::milliseconds(300)); };
    {
        DesktopFixture fixture;
        auto injector = chast::InputInjector::create(true, &error, {}, layout, [] { return false; },
            {}, fixture.observer(), fixture.api(), [&fixture] { return fixture.current(); });
        check(injector != nullptr, "desktop-switch injector starts with a dry-run desktop");
        if (injector) {
            chast::InputEvent left;
            left.kind = chast::InputKind::Mouse;
            left.mouse.action = chast::MouseAction::ButtonDown;
            left.mouse.buttons = chast::kMouseLeft;
            // The bitmap keeps Ctrl down; a zero bitmap would lift it first.
            left.modifiers = chast::kModifierLeftCtrl;
            check(injector->submit_and_wait(input_key(0xE0, true)) && injector->submit_and_wait(left),
                  "Ctrl and the left button are held on the Default desktop");
            fixture.set("Winlogon");
            next_look();
            check(injector->submit_and_wait(mouse_move()), "input continues on the secure desktop");
            auto cleanup = injector->cleanup_status();
            check(cleanup.abandoned_desktop_states == 1 && cleanup.held_keys == 0 &&
                      cleanup.held_buttons == 0 && fixture.releases_on("Winlogon") == 0,
                  "a switch sets the held state aside without lifting it on the new desktop");
            fixture.set("Default");
            check(wait_until([&] { return injector->cleanup_status().abandoned_desktop_states == 0; },
                             std::chrono::seconds(4)),
                  "an idle injector notices the switch back without a new event");
            cleanup = injector->cleanup_status();
            check(cleanup.recovered_desktop_states == 1 && cleanup.held_keys == 0 &&
                      cleanup.held_buttons == 0 && fixture.releases_on("Default") == 2 &&
                      fixture.releases_on("Winlogon") == 0,
                  "the abandoned key and button are released on the desktop they were pressed on");
            injector->stop();
            check(injector->cleanup_status().complete(), "recovered desktop state lets cleanup complete");
        }
    }
    {
        DesktopFixture fixture;
        auto injector = chast::InputInjector::create(true, &error, {}, layout, [] { return false; },
            {}, fixture.observer(), fixture.api(), [&fixture] { return fixture.current(); });
        check(injector != nullptr, "stopped-retry injector starts");
        if (injector) {
            check(injector->submit_and_wait(input_key(0xE1, true)), "Shift is held on the Default desktop");
            fixture.set("Winlogon");
            next_look();
            check(injector->submit_and_wait(mouse_move()), "the session moves to the lock screen");
            injector->stop();
            auto cleanup = injector->cleanup_status();
            check(cleanup.thread_joined && !cleanup.complete() && cleanup.abandoned_desktop_states == 1,
                  "stopping on another desktop keeps the abandoned state unresolved");
            cleanup = injector->retry_abandoned_release();
            check(!cleanup.complete() && cleanup.abandoned_desktop_states == 1 &&
                      fixture.releases_on("Winlogon") == 0 && fixture.releases_on("Default") == 0,
                  "a retry while the other desktop has input releases nothing");
            fixture.set("Default");
            cleanup = injector->retry_abandoned_release();
            check(cleanup.complete() && cleanup.thread_joined && cleanup.recovered_desktop_states == 1 &&
                      fixture.releases_on("Default") == 1 && fixture.releases_on("Winlogon") == 0,
                  "a retry after the switch back releases the key there and completes cleanup");
            const size_t calls = fixture.calls.size();
            cleanup = injector->retry_abandoned_release();
            check(cleanup.complete() && fixture.calls.size() == calls,
                  "a completed cleanup is not retried again");
        }
    }
    {
        DesktopFixture fixture;
        auto injector = chast::InputInjector::create(true, &error, {}, layout, [] { return false; },
            {}, fixture.observer(), fixture.api(), [&fixture] { return fixture.current(); });
        check(injector != nullptr, "transient stopped recovery injector starts");
        if (injector) {
            check(injector->submit_and_wait(input_key(0x04, true)), "A is held before stopped recovery");
            fixture.set("Winlogon");
            next_look();
            check(injector->submit_and_wait(mouse_move()), "stopped recovery moves to Winlogon");
            injector->stop();
            { std::lock_guard lock(fixture.mutex); fixture.fail_key_up = true; }
            fixture.set("Default");
            auto cleanup = injector->retry_abandoned_release();
            check(!cleanup.complete() && cleanup.abandoned_desktop_states == 1 &&
                      cleanup.held_keys == 0 && cleanup.recovered_desktop_states == 0 &&
                      fixture.releases_on("Default") == 1,
                  "failed post-stop release keeps its desktop obligation retryable");
            fixture.set("Winlogon");
            cleanup = injector->retry_abandoned_release();
            check(cleanup.abandoned_desktop_states == 1 && fixture.releases_on("Winlogon") == 0,
                  "a failed stopped recovery is never released on a different desktop");
            { std::lock_guard lock(fixture.mutex); fixture.fail_key_up = false; }
            fixture.set("Default");
            cleanup = injector->retry_abandoned_release();
            check(cleanup.complete() && cleanup.recovered_desktop_states == 1 &&
                      fixture.releases_on("Default") == 2,
                  "a later post-stop retry completes after transient API failure");
        }
    }
    {
        DesktopFixture fixture;
        auto injector = chast::InputInjector::create(true, &error, {}, layout, [] { return false; },
            {}, fixture.observer(), fixture.api(), [&fixture] { return fixture.current(); });
        check(injector != nullptr, "failed-recovery injector starts");
        if (injector) {
            check(injector->submit_and_wait(input_key(0xE2, true)), "Alt is held on the Default desktop");
            fixture.set("Winlogon");
            next_look();
            check(injector->submit_and_wait(mouse_move()), "the session moves to a UAC prompt");
            {
                std::lock_guard lock(fixture.mutex);
                fixture.fail_key_up = true;
            }
            fixture.set("Default");
            next_look();
            // The viewer still reports Alt down, so only the recovery lifts it.
            chast::InputEvent move = mouse_move();
            move.modifiers = chast::kModifierLeftAlt;
            check(injector->submit_and_wait(move),
                  "a failed recovery release does not fail the event that triggered it");
            auto cleanup = injector->cleanup_status();
            check(cleanup.abandoned_desktop_states == 0 && cleanup.held_keys == 1 &&
                      cleanup.recovered_desktop_states == 0 && !cleanup.complete(),
                  "a refused recovery release stays held on its own desktop, failing closed");
            injector->stop();
            cleanup = injector->cleanup_status();
            check(!cleanup.complete() && cleanup.held_keys == 1 && cleanup.abandoned_desktop_states == 0,
                  "stop keeps the refused key unresolved after its bounded retries");
            const size_t calls = fixture.calls.size();
            cleanup = injector->retry_abandoned_release();
            check(fixture.calls.size() == calls + 1 && !cleanup.complete() && cleanup.held_keys == 1,
                  "the post-stop original desktop retry preserves another definite key-up failure");
            { std::lock_guard lock(fixture.mutex); fixture.fail_key_up = false; }
            cleanup = injector->retry_abandoned_release();
            check(fixture.calls.size() == calls + 2 && cleanup.complete(),
                  "the stopped original owner releases the current desktop key when its backend recovers");
        }
    }
}
}

int main() {
    using chast_viewer::valid_remote_shortcut;
    check(valid_remote_shortcut(0x3a, 1), "Ctrl+F1 binding is valid");
    check(!valid_remote_shortcut(0xe3, 1) && !valid_remote_shortcut(0x29, 1),
          "GUI and Escape keys cannot be bound");
    check(!valid_remote_shortcut(0x2b, 2) && !valid_remote_shortcut(0x3d, 2),
          "Alt+Tab and Alt+F4 are reserved by Windows");
    check(!valid_remote_shortcut(0x29, 5) && !valid_remote_shortcut(0x2b, 3),
          "task-manager and Windows switcher chords are reserved");
    check(!valid_remote_shortcut(0x04, 0) && !valid_remote_shortcut(0x04, 8),
          "shortcut modifiers must be in range");
    chast_viewer::KeyboardState state;
    chast::InputEvent event;
    bool escape = false;
    int shortcut_action = chast_viewer::kNoShortcutMatched;
    auto key = [&](DWORD vk, DWORD scan, bool down, DWORD flags = 0, bool relative = false) {
        KBDLLHOOKSTRUCT data{};
        data.vkCode = vk;
        data.scanCode = scan;
        data.flags = flags;
        return state.Handle(data, down, 0, relative, event, escape, shortcut_action);
    };
    check(key('A', 0x1E, true) && event.key.hid_usage == 4, "A maps physically");
    check(key('A', 0x1E, true) && event.kind == chast::InputKind::Key &&
          event.key.action == chast::KeyAction::Down, "ordinary repeats are forwarded");
    check(key('A', 0x1E, false) && event.key.action == chast::KeyAction::Up,
          "repeat sequence ends with one release");

    state.Reset();
    state.SetShortcuts({{chast_viewer::RemoteShortcutAction::kToggleFullscreen,
                         0x3a, 1}});
    key(VK_LCONTROL, 0x1d, true);
    check(key(VK_F1, 0x3b, true) &&
              shortcut_action == static_cast<int>(
                  chast_viewer::RemoteShortcutAction::kToggleFullscreen),
          "configured Ctrl+F1 triggers its session action");
    check(key(VK_F1, 0x3b, true) &&
              shortcut_action == chast_viewer::kShortcutKeySuppressed,
          "configured shortcut repeats remain suppressed");
    check(key(VK_F1, 0x3b, false) &&
              shortcut_action == chast_viewer::kShortcutKeySuppressed,
          "configured shortcut release remains local");
    key(VK_LCONTROL, 0x1d, false);
    check(key(VK_F1, 0x3b, true) && event.key.hid_usage == 0x3a,
          "the bound key passes through when its modifier is absent");

    state.Reset();
    check(key(VK_LCONTROL, 0x21D, true) && event.kind != chast::InputKind::Key &&
          state.modifiers() == 0, "synthetic AltGr Ctrl is filtered by provenance");
    check(key(VK_RMENU, 0x38, true, LLKHF_EXTENDED) &&
          event.modifiers == chast::kModifierRightAlt, "AltGr carries only RightAlt");
    key(VK_RMENU, 0x38, false, LLKHF_EXTENDED);
    key(VK_LCONTROL, 0x21D, false);
    check(state.modifiers() == 0, "AltGr release leaves no Ctrl");
    key(VK_LCONTROL, 0x1D, true);
    key(VK_RMENU, 0x38, true, LLKHF_EXTENDED);
    check(event.modifiers == (chast::kModifierLeftCtrl | chast::kModifierRightAlt),
          "real Ctrl+RightAlt is preserved");
    check(key(VK_RMENU, 0x38, true, LLKHF_EXTENDED) &&
          event.kind != chast::InputKind::Key, "modifier repeats are filtered");
    key(VK_LCONTROL, 0x21D, true);
    key(VK_LCONTROL, 0x21D, false);
    check(state.modifiers() == (chast::kModifierLeftCtrl | chast::kModifierRightAlt),
          "synthetic Ctrl edges cannot release a physically held Ctrl");
    state.Reset(chast::kModifierLeftShift);
    key('Q', 0x1E, true);
    check(event.key.hid_usage == 0x04 && event.modifiers == chast::kModifierLeftShift,
          "focus resume uses physical position and tracked modifiers");
    key(VK_LSHIFT, 0x2A, false);
    check(state.modifiers() == 0, "modifier held before capture can be released");

    state.Reset();
    check(!key(VK_CAPITAL, 0x3A, true) && !key(VK_NUMLOCK, 0x45, true),
          "Caps and Num remain local for lock-state tracking");
    state.SetLegacy(true);
    check(!key(VK_CAPITAL, 0x3A, true), "Caps stays local in legacy mode too");
    check(key('A', 0x1E, true) && event.kind == chast::InputKind::LegacyKey &&
          event.legacy_key.virtual_key == 'A' &&
          event.legacy_key.action == chast::KeyAction::Down,
          "legacy mode sends the hook's virtual key");
    check(key('A', 0x1E, true) && event.kind == chast::InputKind::LegacyKey,
          "legacy repeats keep the virtual key");
    check(key('A', 0x1E, false) && event.legacy_key.action == chast::KeyAction::Up,
          "legacy release keeps the virtual key");
    check(key(VK_VOLUME_MUTE, 0x20, true, LLKHF_EXTENDED) &&
          event.kind == chast::InputKind::LegacyKey &&
          event.legacy_key.virtual_key == VK_VOLUME_MUTE,
          "legacy forwards named keys without a HID usage");
    check(key(VK_LSHIFT, 0x2A, true) && event.kind == chast::InputKind::LegacyKey &&
          event.legacy_key.virtual_key == VK_LSHIFT &&
          state.modifiers() == chast::kModifierLeftShift,
          "legacy modifiers update the input-state bitmap");
    check(key(VK_LSHIFT, 0x2A, true) && event.kind != chast::InputKind::LegacyKey,
          "legacy modifier repeats are filtered");
    key(VK_LSHIFT, 0x2A, false);
    check(state.modifiers() == 0, "legacy modifier release clears the bitmap");
    state.SetLegacy(false);
    state.Reset();
    check(!key(VK_VOLUME_MUTE, 0x20, true, LLKHF_EXTENDED),
          "map mode still drops keys without a HID usage");
    check(key('A', 0x1E, true) && event.kind == chast::InputKind::Key,
          "leaving legacy mode restores HID events");
    key(VK_LWIN, 0x5B, true, LLKHF_EXTENDED);
    check(event.key.hid_usage == 0xE3 && event.modifiers == chast::kModifierLeftGui,
          "Win is captured");
    state.Reset();
    key(VK_LMENU, 0x38, true);
    key(VK_TAB, 0x0F, true);
    check(event.key.hid_usage == 0x2B && event.modifiers == chast::kModifierLeftAlt,
          "Alt+Tab retains Alt");
    key(VK_LCONTROL, 0x1D, true);
    key(VK_LSHIFT, 0x2A, true);
    key('R', 0x13, true, 0, true);
    check(escape && event.kind != chast::InputKind::Key, "relative escape is local");
    key('R', 0x13, true);
    check(!escape && event.kind != chast::InputKind::Key, "escape repeats stay local");
    key('R', 0x13, false);
    check(event.kind != chast::InputKind::Key, "escape release stays local");
    key('R', 0x13, true);
    check(event.key.hid_usage == 0x15, "next independent R is forwarded");

    INPUT input{};
    {
        chast_viewer::KeyboardState translated;
        auto local_key = [&](DWORD vk, DWORD scan, bool down, bool composing = false, DWORD flags = 0) {
            KBDLLHOOKSTRUCT data{};
            data.vkCode = vk; data.scanCode = scan; data.flags = flags;
            return translated.Handle(data, down, 0, false, event, escape,
                                     shortcut_action, true, composing);
        };
        translated.SetShortcuts({
            {chast_viewer::RemoteShortcutAction::kToggleControl, 0x14, 2}});
        check(!local_key('A', 0x1e, true) && event.kind != chast::InputKind::Key,
              "local layout owns printable key down");
        check(!local_key('A', 0x1e, false) && event.kind != chast::InputKind::Key,
              "text key up cannot leak a physical key");
        check(local_key(VK_RETURN, 0x1c, true) && event.key.hid_usage == 0x28,
              "Enter outside composition is remote");
        local_key(VK_RETURN, 0x1c, false);
        check(!local_key(VK_RETURN, 0x1c, true, true), "IME owns candidate confirmation");
        check(!local_key(VK_RETURN, 0x1c, false, false), "IME confirmation up stays local after composition ends");
        check(local_key(VK_BACK, 0x0e, true), "Backspace outside composition is remote");
        local_key(VK_BACK, 0x0e, false);
        check(!local_key(VK_BACK, 0x0e, true, true), "IME owns editing the preedit");
        local_key(VK_BACK, 0x0e, false);
        check(!local_key(VK_LCONTROL, 0x1d, true), "Ctrl remains visible to the local IME");
        check(local_key('C', 0x2e, true) && event.modifiers == chast::kModifierLeftCtrl,
              "Ctrl+C is still a remote shortcut");
        check(!local_key(VK_LCONTROL, 0x1d, false) && event.kind == chast::InputKind::Key,
              "remote shortcut modifier is released while local Ctrl also lifts");
        check(local_key('C', 0x2e, false) && event.key.action == chast::KeyAction::Up,
              "shortcut up retains routing after Ctrl lifts");
        local_key(VK_LCONTROL, 0x1d, true);
        check(!local_key(VK_SPACE, 0x39, true), "Ctrl+Space can toggle local IME");
        local_key(VK_SPACE, 0x39, false); local_key(VK_LCONTROL, 0x1d, false);
        check(!local_key(VK_LCONTROL, 0x21d, true), "synthetic AltGr Ctrl reaches the local layout");
        local_key(VK_RMENU, 0x38, true, false, LLKHF_EXTENDED);
        check(!local_key('Q', 0x10, true) &&
                  shortcut_action == chast_viewer::kNoShortcutMatched,
              "AltGr character remains local text and does not trigger a shortcut");
    }
    const HKL us_layout = LoadKeyboardLayoutW(L"00000409", KLF_NOTELLSHELL);
    const HKL german_layout = LoadKeyboardLayoutW(L"00000407", KLF_NOTELLSHELL);
    check(us_layout != nullptr && german_layout != nullptr,
          "US and German layouts load for deterministic mapping checks");
    for (const HKL layout : {us_layout, german_layout}) {
        for (const bool down : {true, false}) {
            check(chast::make_keyboard_input(0x53, down, input, layout) &&
                  input.ki.wVk == VK_NUMLOCK && input.ki.wScan == 0x45 &&
                  (input.ki.dwFlags & KEYEVENTF_EXTENDEDKEY) != 0 &&
                  ((input.ki.dwFlags & KEYEVENTF_KEYUP) == 0) == down,
                  "Num Lock press/release keeps its VK and extended flag across layouts");
        }
    }
    check(chast::make_keyboard_input(0x1C, true, input, german_layout) &&
          input.ki.wVk == 'Z' && input.ki.wScan == 0x15 &&
          (input.ki.dwFlags & KEYEVENTF_SCANCODE) == 0,
          "German layout maps the physical US-Y position to VK_Z");
    check(chast::make_keyboard_input(0x1D, true, input, german_layout) &&
          input.ki.wVk == 'Y' && input.ki.wScan == 0x2C,
          "German layout maps the physical US-Z position to VK_Y");
    HKL ime_layout = nullptr;
    for (const wchar_t* id : {L"00000804", L"E0080804", L"E0200804"}) {
        const HKL candidate = LoadKeyboardLayoutW(id, KLF_NOTELLSHELL);
        if (candidate != nullptr && ImmIsIME(candidate)) {
            ime_layout = candidate;
            break;
        }
    }
    check(chast::make_scancode_input(0x1C, true, input) && input.ki.wVk == 0 &&
          input.ki.wScan == 0x15 && (input.ki.dwFlags & KEYEVENTF_SCANCODE) != 0,
          "raw scan-code control remains available for diagnostics");
    check(chast::make_keyboard_input(0x55, true, input) && input.ki.wScan == 0x37 &&
          (input.ki.dwFlags & KEYEVENTF_EXTENDEDKEY) == 0, "multiply is not PrintScreen");
    check(chast::make_keyboard_input(0x46, true, input) &&
          (input.ki.dwFlags & KEYEVENTF_EXTENDEDKEY) != 0, "PrintScreen stays extended");
    check(chast::make_keyboard_input(0x48, true, input) && input.ki.wVk == VK_PAUSE &&
          (input.ki.dwFlags & KEYEVENTF_SCANCODE) == 0, "Pause uses virtual-key fallback");
    check(chast::make_keyboard_input(0x48, false, input) &&
          (input.ki.dwFlags & KEYEVENTF_KEYUP) != 0, "Pause releases correctly");
    check(chast::make_legacy_keyboard_input('A', true, input) &&
          is_virtual_key(input, 'A', true) && !(input.ki.dwFlags & KEYEVENTF_EXTENDEDKEY),
          "legacy letters inject by virtual key");
    check(chast::make_legacy_keyboard_input(VK_LEFT, false, input) &&
          is_virtual_key(input, VK_LEFT, false, true),
          "legacy arrows keep the extended flag");
    check(!chast::make_legacy_keyboard_input(VK_PACKET, true, input),
          "legacy mode rejects VK_PACKET");
    check(!chast::make_legacy_keyboard_input(0, true, input),
          "legacy mode rejects an empty virtual key");
    for (uint16_t usage = 0x68; usage <= 0x73; ++usage) {
        check(chast::make_keyboard_input(usage, true, input) &&
              chast::windows_key_to_hid(VK_F13 + usage - 0x68, input.ki.wScan, false) == usage,
              "F13-F24 round-trip");
    }

    std::string error;
    const std::function<HKL()> us_layout_provider = [us_layout] { return us_layout; };
    if (us_layout != nullptr && german_layout != nullptr) {
        {
            std::atomic<HKL> active_layout{german_layout};
            std::promise<void> down_injected;
            auto down_future = down_injected.get_future();
            std::vector<INPUT> injected;
            auto injector = chast::InputInjector::create(true, &error,
                [&](const INPUT& value) {
                    injected.push_back(value);
                    if (injected.size() == 1) down_injected.set_value();
                },
                [&] { return active_layout.load(); },
                [] { return false; });
            check(injector != nullptr, "layout-snapshot observer starts");
            if (injector) {
                injector->submit(input_key(0x1C, true));
                const bool down_ready = down_future.wait_for(std::chrono::seconds(2)) ==
                    std::future_status::ready;
                check(down_ready, "German-layout key down reaches the injector");
                active_layout.store(us_layout);
                injector->submit(input_key(0x1C, false));
                injector->stop();
                check(down_ready && injected.size() == 2 &&
                      injected[0].ki.wVk == 'Z' && injected[1].ki.wVk == 'Z' &&
                      is_key(injected[0], 0x15, true) &&
                      is_key(injected[1], 0x15, false),
                      "key up reuses the key-down VK after a layout change");
            }
        }
        if (ime_layout != nullptr) {
            std::atomic<HKL> active_layout{ime_layout};
            std::promise<void> down_injected;
            auto down_future = down_injected.get_future();
            std::vector<INPUT> injected;
            auto injector = chast::InputInjector::create(true, &error,
                [&](const INPUT& value) {
                    injected.push_back(value);
                    if (injected.size() == 1) down_injected.set_value();
                },
                [&] { return active_layout.load(); },
                [] { return true; });
            check(injector != nullptr, "IME-layout observer starts");
            if (injector) {
                injector->submit(input_key(0x04, true));
                const bool down_ready = down_future.wait_for(std::chrono::seconds(2)) ==
                    std::future_status::ready;
                check(down_ready, "IME-layout key down reaches the injector");
                active_layout.store(german_layout);
                injector->submit(input_key(0x04, false));
                injector->stop();
                check(down_ready && injected.size() == 2 &&
                      injected[0].ki.wVk == 0 && injected[1].ki.wVk == 0 &&
                      is_key(injected[0], 0x1E, true) &&
                      is_key(injected[1], 0x1E, false),
                      "IME key up retains scan-code mode after a layout change");
            }
        }
        {
            const SHORT at_key = VkKeyScanExW(L'@', german_layout);
            check(at_key != -1 && ((static_cast<WORD>(at_key) >> 8) & 0x06) == 0x06,
                  "German layout identifies @ on its Ctrl+Alt layer");
            std::vector<INPUT> injected;
            auto injector = chast::InputInjector::create(true, &error,
                [&](const INPUT& value) { injected.push_back(value); },
                [=] { return german_layout; },
                [] { return false; });
            check(injector != nullptr, "German AltGr observer starts");
            if (injector) {
                const uint16_t altgr = chast::kModifierRightAlt;
                injector->submit(input_key(0xE6, true, altgr));
                injector->submit(input_key(0x14, true, altgr));
                injector->submit(input_key(0x14, false, altgr));
                injector->submit(input_key(0xE6, false));
                injector->stop();
                check(injected.size() == 6 &&
                      is_key(injected[0], 0x1D, true) &&
                      injected[0].ki.wVk == VK_LCONTROL &&
                      is_key(injected[1], 0x38, true, true) &&
                      is_key(injected[2], 0x10, true) &&
                      is_key(injected[3], 0x10, false) &&
                      is_key(injected[4], 0x38, false, true) &&
                      is_key(injected[5], 0x1D, false),
                      "AltGr adds one Ctrl companion and releases it after RightAlt");
            }
        }
        {
            std::vector<INPUT> injected;
            auto injector = chast::InputInjector::create(true, &error,
                [&](const INPUT& value) { injected.push_back(value); },
                [=] { return us_layout; },
                [] { return false; });
            check(injector != nullptr, "US RightAlt observer starts");
            if (injector) {
                const uint16_t altgr = chast::kModifierRightAlt;
                injector->submit(input_key(0xE6, true, altgr));
                injector->submit(input_key(0x14, true, altgr));
                injector->submit(input_key(0x14, false, altgr));
                injector->submit(input_key(0xE6, false));
                injector->stop();
                check(injected.size() == 4 &&
                      is_key(injected[0], 0x38, true, true) &&
                      is_key(injected[1], 0x10, true) &&
                      is_key(injected[2], 0x10, false) &&
                      is_key(injected[3], 0x38, false, true),
                      "US RightAlt does not gain a synthetic Ctrl");
            }
        }
    }
    {
        std::vector<INPUT> injected;
        auto injector = chast::InputInjector::create(true, &error,
            [&](const INPUT& value) { injected.push_back(value); }, us_layout_provider);
        check(injector != nullptr, "sequence observer starts");
        if (injector) {
            const uint16_t ctrl = chast::kModifierLeftCtrl;
            const uint16_t chord = ctrl | chast::kModifierRightAlt;
            injector->submit(input_key(0xE0, true, ctrl));
            injector->submit(input_key(0xE6, true, chord));
            injector->submit(input_key(0x04, true, chord));
            injector->submit(input_key(0x04, false, chord));
            injector->submit(input_key(0xE6, false, ctrl));
            injector->submit(input_key(0xE0, false));
            injector->stop();
            check(injected.size() == 6 &&
                is_key(injected[0], 0x1D, true) &&
                is_key(injected[1], 0x38, true, true) &&
                is_key(injected[2], 0x1E, true) &&
                is_key(injected[3], 0x1E, false) &&
                is_key(injected[4], 0x38, false, true) &&
                is_key(injected[5], 0x1D, false),
                "real Ctrl stays held throughout RightAlt+A, not folded into AltGr");
        }
    }
    {
        std::vector<INPUT> injected;
        auto injector = chast::InputInjector::create(true, &error,
            [&](const INPUT& value) { injected.push_back(value); }, us_layout_provider);
        check(injector != nullptr, "legacy sequence observer starts");
        if (injector) {
            const uint16_t ctrl = chast::kModifierLeftCtrl;
            injector->submit(legacy_key(VK_LCONTROL, true, ctrl));
            injector->submit(legacy_key('C', true, ctrl));
            injector->submit(legacy_key('C', false, ctrl));
            injector->submit(legacy_key(VK_LCONTROL, false));
            injector->stop();
            check(injected.size() == 4 &&
                is_virtual_key(injected[0], VK_LCONTROL, true) &&
                is_virtual_key(injected[1], 'C', true) &&
                is_virtual_key(injected[2], 'C', false) &&
                is_virtual_key(injected[3], VK_LCONTROL, false),
                "legacy Ctrl+C keeps its chord through the shared modifier bitmap");
        }
    }
    {
        std::vector<INPUT> injected;
        auto injector = chast::InputInjector::create(true, &error,
            [&](const INPUT& value) { injected.push_back(value); }, us_layout_provider);
        check(injector != nullptr, "lock sequence observer starts");
        if (injector) {
            injector->submit(input_key(0x1E, true, chast::kLockCaps));
            injector->submit(input_key(0x1E, false, chast::kLockCaps));
            injector->stop();
            check(injected.size() == 10 &&
                is_key(injected[0], 0x3A, true) && is_key(injected[1], 0x3A, false) &&
                is_key(injected[2], 0x02, true) &&
                is_key(injected[3], 0x3A, true) && is_key(injected[4], 0x3A, false) &&
                is_key(injected[7], 0x02, false),
                "Caps is temporarily synchronized for layout-dependent digit keys");
        }
    }
    {
        std::vector<INPUT> injected;
        auto injector = chast::InputInjector::create(true, &error,
            [&](const INPUT& value) { injected.push_back(value); }, us_layout_provider);
        check(injector != nullptr, "text observer starts");
        if (injector) {
            injector->submit_text("A\n\t");
            injector->stop();
            bool tagged = injected.size() == 6;
            for (const auto& value : injected) {
                tagged = tagged && value.ki.dwExtraInfo == chast::kInputInjectionTag;
            }
            check(tagged, "Unicode and virtual-key text injection cannot echo into capture");
        }
    }
    {
        std::promise<void> entered;
        auto entered_future = entered.get_future();
        std::promise<void> resume;
        auto resume_future = resume.get_future();
        std::vector<INPUT> injected;
        auto injector = chast::InputInjector::create(true, &error,
            [&](const INPUT& value) {
                injected.push_back(value);
                if (injected.size() == 1) {
                    entered.set_value();
                    resume_future.wait();
                }
            }, us_layout_provider);
        check(injector != nullptr, "saturation observer starts");
        if (injector) {
            injector->submit(input_key(0x04, true));
            const bool ready = entered_future.wait_for(std::chrono::seconds(2)) ==
                std::future_status::ready;
            check(ready, "first down reaches injection before queue saturation");
            if (ready) {
                for (int i = 0; i < 1024; ++i) injector->submit(input_key(0x05, true));
                injector->release_held();
            }
            resume.set_value();
            injector->stop();
            check(ready && injected.size() == 2 &&
                is_key(injected[0], 0x1E, true) && is_key(injected[1], 0x1E, false) &&
                injector->stats().dropped == 1024,
                "a full queue still releases the key already held on the host");
        }
    }
    {
        std::promise<void> entered;
        auto entered_future = entered.get_future();
        std::promise<void> resume;
        auto resume_future = resume.get_future();
        std::vector<INPUT> injected;
        auto injector = chast::InputInjector::create(true, &error,
            [&](const INPUT& value) {
                injected.push_back(value);
                if (injected.size() == 1) {
                    entered.set_value();
                    resume_future.wait();
                }
            }, us_layout_provider);
        check(injector != nullptr, "synchronous injection observer starts");
        if (injector) {
            auto submitted = std::async(std::launch::async, [&] {
                return injector->submit_and_wait(input_key(0x04, true));
            });
            const bool entered_injection = entered_future.wait_for(
                std::chrono::seconds(2)) == std::future_status::ready;
            check(entered_injection,
                  "synchronous input reaches the injection boundary");
            const bool returned_before_injection = submitted.wait_for(
                std::chrono::milliseconds(50)) == std::future_status::ready;
            check(!returned_before_injection,
                  "synchronous input retains its caller until the injection attempt completes");
            resume.set_value();
            const bool processed = submitted.get();
            check(entered_injection && !returned_before_injection && processed &&
                      injected.size() == 1 && is_key(injected[0], 0x1E, true),
                  "synchronous submission returns after the ordered input attempt");
            injector->stop();
        }
    }
    {
        std::vector<std::string> order;
        std::vector<chast::InputSideEffectIntent> prepared;
        std::vector<chast::InputSideEffectResult> completed;
        chast::InputSideEffectObserver observer;
        observer.prepare = [&](const chast::InputSideEffectIntent& intent) {
            order.push_back("prepare");
            prepared.push_back(intent);
            return true;
        };
        observer.complete = [&](const chast::InputSideEffectResult& result) {
            order.push_back("result");
            completed.push_back(result);
            return true;
        };
        auto api_result = [&](const chast::InputSideEffectIntent& intent) {
            order.push_back("api");
            check(intent.api == chast::InputSideEffectApi::SendInput &&
                      intent.inputs.size() == 1,
                  "SendInput observer receives its exact one-input payload");
            return chast::DryRunInputApiResult{1u, ERROR_SUCCESS};
        };
        auto injector = chast::InputInjector::create(
            true, &error, {}, us_layout_provider, [] { return false; }, {},
            std::move(observer), api_result);
        check(injector != nullptr, "side-effect observer starts in dry-run mode");
        if (injector) {
            const bool down = injector->submit_and_wait(input_key(0x04, true));
            const bool up = injector->submit_and_wait(input_key(0x04, false));
            injector->stop();
            check(down && up && order == std::vector<std::string>{
                      "prepare", "api", "result", "prepare", "api", "result"} &&
                      prepared.size() == 2 && completed.size() == 2 &&
                      prepared[0].sequence == 1 && prepared[1].sequence == 2 &&
                      completed[0].sequence == prepared[0].sequence &&
                      completed[1].sequence == prepared[1].sequence &&
                      completed[0].api_succeeded && completed[1].api_succeeded,
                  "each successful API call is prepared, invoked, and acknowledged in order");
        }
    }
    {
        int prepare_calls = 0;
        int api_calls = 0;
        int result_calls = 0;
        chast::InputSideEffectObserver observer;
        observer.prepare = [&](const chast::InputSideEffectIntent&) {
            ++prepare_calls;
            return false;
        };
        observer.complete = [&](const chast::InputSideEffectResult&) {
            ++result_calls;
            return true;
        };
        auto injector = chast::InputInjector::create(
            true, &error, {}, us_layout_provider, [] { return false; }, {},
            std::move(observer), [&](const chast::InputSideEffectIntent&) {
                ++api_calls;
                return chast::DryRunInputApiResult{1u, ERROR_SUCCESS};
            });
        check(injector != nullptr, "prepare-veto observer starts");
        if (injector) {
            const bool first = injector->submit_and_wait(input_key(0x04, true));
            const bool second = injector->submit_and_wait(input_key(0x04, false));
            injector->stop();
            check(!first && !second && prepare_calls == 1 && api_calls == 0 &&
                      result_calls == 0,
                  "prepare rejection blocks injection and permanently fails closed");
        }
    }
    {
        std::vector<chast::InputSideEffectResult> results;
        chast::InputSideEffectObserver observer;
        observer.prepare = [](const chast::InputSideEffectIntent&) { return true; };
        observer.complete = [&](const chast::InputSideEffectResult& result) {
            results.push_back(result);
            return true;
        };
        auto injector = chast::InputInjector::create(
            true, &error, {}, us_layout_provider, [] { return false; }, {},
            std::move(observer), [](const chast::InputSideEffectIntent&) {
                return chast::DryRunInputApiResult{0u, ERROR_ACCESS_DENIED};
            });
        check(injector != nullptr, "API-failure observer starts");
        if (injector) {
            const bool accepted = injector->submit_and_wait(input_key(0x04, true));
            injector->stop();
            check(!accepted && results.size() == 1 &&
                      results[0].api == chast::InputSideEffectApi::SendInput &&
                      results[0].return_value == 0 &&
                      results[0].last_error == ERROR_ACCESS_DENIED &&
                      !results[0].api_succeeded,
                  "a definite SendInput failure reaches the caller as a failed ACK");
        }
    }
    {
        std::vector<chast::InputSideEffectResult> results;
        uint32_t simulated_calls = 0;
        chast::InputSideEffectObserver observer;
        observer.prepare = [](const chast::InputSideEffectIntent&) { return true; };
        observer.complete = [&](const chast::InputSideEffectResult& result) {
            results.push_back(result);
            return true;
        };
        auto injector = chast::InputInjector::create(
            true, &error, {}, us_layout_provider, [] { return false; }, {},
            std::move(observer), [&](const chast::InputSideEffectIntent&) {
                return chast::DryRunInputApiResult{
                    ++simulated_calls == 2 ? 0u : 1u, ERROR_SUCCESS};
            });
        check(injector != nullptr, "multi-call result observer starts");
        if (injector) {
            chast::InputEvent mouse;
            mouse.kind = chast::InputKind::Mouse;
            mouse.mouse.action = chast::MouseAction::ButtonDown;
            mouse.mouse.buttons = chast::kMouseLeft | chast::kMouseBack;
            const bool accepted = injector->submit_and_wait(mouse);
            injector->stop();
            check(!accepted && simulated_calls == 3 && results.size() == 3 &&
                      results[0].api_succeeded && !results[1].api_succeeded,
                  "one failed constituent API call makes the full input ACK fail");
        }
    }
    {
        int prepare_calls = 0;
        int api_calls = 0;
        int result_calls = 0;
        chast::InputSideEffectObserver observer;
        observer.prepare = [&](const chast::InputSideEffectIntent&) {
            ++prepare_calls;
            return true;
        };
        observer.complete = [&](const chast::InputSideEffectResult&) {
            ++result_calls;
            return false;  // Simulate losing the result-channel acknowledgement.
        };
        auto injector = chast::InputInjector::create(
            true, &error, {}, us_layout_provider, [] { return false; }, {},
            std::move(observer), [&](const chast::InputSideEffectIntent&) {
                ++api_calls;
                return chast::DryRunInputApiResult{1u, ERROR_SUCCESS};
            });
        check(injector != nullptr, "unknown-result observer starts");
        if (injector) {
            const bool first = injector->submit_and_wait(input_key(0x04, true));
            const bool second = injector->submit_and_wait(input_key(0x04, false));
            injector->stop();
            check(!first && !second && prepare_calls == 1 && api_calls == 1 &&
                      result_calls == 1,
                  "lost result acknowledgement leaves intent unresolved and blocks later effects");
        }
    }
    {
        const auto exercise_pointer_api = [&](bool pen, bool api_success) {
            std::vector<chast::InputSideEffectIntent> prepared;
            std::vector<chast::InputSideEffectResult> completed;
            chast::InputSideEffectObserver observer;
            observer.prepare = [&](const chast::InputSideEffectIntent& intent) {
                prepared.push_back(intent);
                return true;
            };
            observer.complete = [&](const chast::InputSideEffectResult& result) {
                completed.push_back(result);
                return true;
            };
            auto injector = chast::InputInjector::create(
                true, &error, {}, us_layout_provider, [] { return false; }, {},
                std::move(observer), [=](const chast::InputSideEffectIntent&) {
                    return chast::DryRunInputApiResult{
                        api_success ? 1u : 0u, ERROR_SUCCESS};
                });
            check(injector != nullptr, pen ? "pen observer starts" : "touch observer starts");
            if (!injector) return false;
            const auto down_event = pen ? pen_event(chast::TouchAction::Down)
                                        : touch_event(chast::TouchAction::Down);
            const auto up_event = pen ? pen_event(chast::TouchAction::Up)
                                      : touch_event(chast::TouchAction::Up);
            const bool down = injector->submit_and_wait(down_event);
            bool up = false;
            if (api_success) up = injector->submit_and_wait(up_event);
            injector->stop();
            const auto expected_api = pen
                ? chast::InputSideEffectApi::InjectSyntheticPointerInput
                : chast::InputSideEffectApi::InjectTouchInput;
            const size_t expected_calls = api_success ? 2 : 1;
            bool payload_ok = prepared.size() == expected_calls &&
                              completed.size() == expected_calls;
            for (size_t i = 0; i < prepared.size(); ++i) {
                payload_ok = payload_ok && prepared[i].api == expected_api &&
                             completed[i].api == expected_api &&
                             completed[i].sequence == prepared[i].sequence &&
                             completed[i].api_succeeded == api_success &&
                             completed[i].return_value == (api_success ? 1u : 0u);
                if (pen) {
                    payload_ok = payload_ok && prepared[i].pointer_inputs.size() == 1 &&
                                 prepared[i].touch_contacts.empty();
                } else {
                    payload_ok = payload_ok && prepared[i].touch_contacts.size() == 1 &&
                                 prepared[i].pointer_inputs.empty();
                }
            }
            return payload_ok && down == api_success && up == api_success;
        };
        check(exercise_pointer_api(false, true),
              "touch down/up side effects report exact successful API results");
        check(exercise_pointer_api(false, false),
              "touch API rejection is reported without real input injection");
        check(exercise_pointer_api(true, true),
              "pen down/up side effects report exact successful API results");
        check(exercise_pointer_api(true, false),
              "pen API rejection is reported without real input injection");
    }
    {
        std::vector<chast::InputSideEffectIntent> api_attempts;
        std::vector<chast::InputSideEffectResult> results;
        chast::InputSideEffectObserver observer;
        observer.prepare = [](const chast::InputSideEffectIntent&) { return true; };
        observer.complete = [&](const chast::InputSideEffectResult& result) {
            results.push_back(result);
            return true;
        };
        auto injector = chast::InputInjector::create(
            true, &error, {}, us_layout_provider, [] { return false; }, {},
            std::move(observer), [&](const chast::InputSideEffectIntent& intent) {
                api_attempts.push_back(intent);
                if (api_attempts.size() == 1) {
                    return chast::DryRunInputApiResult{0u, ERROR_NOT_READY};
                }
                return chast::DryRunInputApiResult{1u, ERROR_SUCCESS};
            });
        check(injector != nullptr, "touch ERROR_NOT_READY retry observer starts");
        if (injector) {
            const bool accepted = injector->submit_and_wait(
                touch_event(chast::TouchAction::Down));
            const bool retried_same_frame = accepted && api_attempts.size() == 2 &&
                results.size() == 2 && !results[0].api_succeeded &&
                results[0].last_error == ERROR_NOT_READY && results[1].api_succeeded &&
                results[1].last_error == ERROR_SUCCESS &&
                api_attempts[0].sequence + 1 == api_attempts[1].sequence &&
                api_attempts[0].touch_contacts.size() == 1 &&
                api_attempts[1].touch_contacts.size() == 1 &&
                api_attempts[0].touch_contacts[0].pointerInfo.pointerId ==
                    api_attempts[1].touch_contacts[0].pointerInfo.pointerId &&
                api_attempts[0].touch_contacts[0].pointerInfo.pointerFlags ==
                    api_attempts[1].touch_contacts[0].pointerInfo.pointerFlags;
            injector->stop();
            check(retried_same_frame,
                  "ERROR_NOT_READY retries the identical touch frame with distinct exact API results");
        }
    }
    {
        std::vector<INPUT> injected;
        auto injector = chast::InputInjector::create(true, &error,
            [&](const INPUT& value) { injected.push_back(value); }, us_layout_provider);
        check(injector != nullptr, "legacy lock collision observer starts");
        if (injector) {
            // 0x39 is both VK_9 and the Caps Lock HID usage. Hold the legacy
            // key, then force a Caps tap through a second legacy key; the tap
            // must not consume or untrack the held VK_9.
            injector->submit(legacy_key(0x39, true));
            injector->submit(legacy_key('A', true, chast::kLockCaps));
            injector->submit(legacy_key('A', false, chast::kLockCaps));
            injector->release_held();
            injector->stop();
            check(!injected.empty() &&
                  is_virtual_key(injected.back(), 0x39, false),
                  "lock synchronization leaves the same-numbered legacy key intact");
        }
    }
    {
        unsigned releases = 0;
        auto injector = chast::InputInjector::create(true, &error, {}, us_layout_provider,
            [] { return false; }, {}, {}, [&](const chast::InputSideEffectIntent& intent) {
                const bool up = intent.inputs.size() == 1 && intent.inputs[0].type == INPUT_KEYBOARD &&
                                (intent.inputs[0].ki.dwFlags & KEYEVENTF_KEYUP) != 0;
                if (up && ++releases == 1) return chast::DryRunInputApiResult{0u, ERROR_ACCESS_DENIED};
                return chast::DryRunInputApiResult{1u, ERROR_SUCCESS};
            });
        check(injector != nullptr, "cleanup retry injector starts without physical input");
        if (injector) {
            check(injector->submit_and_wait(input_key(0x04, true)), "cleanup retry holds an actual mapped dry-run key");
            check(!injector->cleanup_status().complete(), "live injector cannot report joined cleanup completion");
            injector->stop();
            const auto cleanup = injector->cleanup_status();
            check(cleanup.complete() && releases == 2 && cleanup.release_attempts == 2 &&
                      cleanup.failed_release_attempts == 1 && injector->stats().failed == 1,
                  "owning-thread stop retries a definite release failure and preserves its evidence");
            injector->stop();
            check(injector->cleanup_status().complete() && releases == 2,
                  "repeated stop preserves the joined result without another OS attempt");
        }
    }
    for (unsigned kind = 0; kind < 4; ++kind) {
        unsigned releases = 0;
        auto injector = chast::InputInjector::create(true, &error, {}, us_layout_provider,
            [] { return false; }, {}, {}, [&](const chast::InputSideEffectIntent& intent) {
                bool up = false;
                for (const auto& value : intent.inputs) {
                    if (value.type == INPUT_KEYBOARD) up |= (value.ki.dwFlags & KEYEVENTF_KEYUP) != 0;
                    if (value.type == INPUT_MOUSE) up |= (value.mi.dwFlags &
                        (MOUSEEVENTF_LEFTUP | MOUSEEVENTF_RIGHTUP | MOUSEEVENTF_MIDDLEUP | MOUSEEVENTF_XUP)) != 0;
                }
                for (const auto& value : intent.touch_contacts)
                    up |= (value.pointerInfo.pointerFlags & POINTER_FLAG_UP) != 0;
                for (const auto& value : intent.pointer_inputs)
                    up |= (value.penInfo.pointerInfo.pointerFlags & POINTER_FLAG_UP) != 0;
                if (up) { ++releases; return chast::DryRunInputApiResult{0u, ERROR_ACCESS_DENIED}; }
                return chast::DryRunInputApiResult{1u, ERROR_SUCCESS};
            });
        check(injector != nullptr, "persistent cleanup failure injector starts");
        if (!injector) continue;
        auto event = kind == 0 ? input_key(0x04, true) : kind == 2 ? touch_event(chast::TouchAction::Down)
                   : kind == 3 ? pen_event(chast::TouchAction::Down) : chast::InputEvent{};
        if (kind == 1) {
            event.kind = chast::InputKind::Mouse;
            event.mouse.action = chast::MouseAction::ButtonDown;
            event.mouse.buttons = chast::kMouseLeft;
        }
        check(injector->submit_and_wait(event), "persistent failure fixture enters its held state");
        injector->stop();
        const auto cleanup = injector->cleanup_status();
        const bool retained = kind == 0 ? cleanup.held_keys == 1 : kind == 1 ? cleanup.held_buttons == chast::kMouseLeft
                            : kind == 2 ? cleanup.touch_contacts == 1 : cleanup.pen_down;
        check(cleanup.thread_joined && cleanup.effects_known && !cleanup.complete() && retained &&
                  cleanup.release_attempts == 3 && cleanup.failed_release_attempts == 3 && releases == 3,
              "joined cleanup retains failed key, mouse, touch or pen releases after bounded attempts");
    }
    {
        chast::InputSideEffectObserver observer;
        observer.prepare = [](const chast::InputSideEffectIntent&) { return true; };
        observer.complete = [](const chast::InputSideEffectResult&) { return false; };
        unsigned calls = 0;
        auto injector = chast::InputInjector::create(true, &error, {}, us_layout_provider,
            [] { return false; }, {}, std::move(observer), [&](const chast::InputSideEffectIntent&) {
                ++calls;
                return chast::DryRunInputApiResult{1u, ERROR_SUCCESS};
            });
        check(injector != nullptr, "unknown cleanup result injector starts");
        if (injector) {
            check(!injector->submit_and_wait(input_key(0x04, true)), "unknown-result down refuses a successful ACK");
            injector->stop();
            const auto cleanup = injector->cleanup_status();
            check(cleanup.thread_joined && !cleanup.effects_known && !cleanup.complete() && calls == 1,
                  "joining cannot turn an unacknowledged side effect into proven cleanup");
        }
    }
    {
        std::promise<void> release_started;
        auto started = release_started.get_future();
        std::promise<void> allow_release;
        const auto allowed = allow_release.get_future().share();
        auto injector = chast::InputInjector::create(true, &error, {}, us_layout_provider,
            [] { return false; }, {}, {}, [&](const chast::InputSideEffectIntent& intent) {
                if (intent.inputs.size() == 1 && intent.inputs[0].type == INPUT_KEYBOARD &&
                    (intent.inputs[0].ki.dwFlags & KEYEVENTF_KEYUP) != 0) {
                    release_started.set_value();
                    if (allowed.wait_for(std::chrono::seconds(3)) != std::future_status::ready)
                        return chast::DryRunInputApiResult{0u, ERROR_TIMEOUT};
                }
                return chast::DryRunInputApiResult{1u, ERROR_SUCCESS};
            });
        check(injector != nullptr, "concurrent stop cleanup injector starts");
        if (injector) {
            check(injector->submit_and_wait(input_key(0x04, true)), "concurrent stop fixture holds a key");
            std::thread first([&] { injector->stop(); });
            check(started.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
                  "first stop reaches its blocked key-release API boundary");
            std::promise<void> second_entered;
            auto second_started = second_entered.get_future();
            std::atomic<bool> second_returned{false};
            std::thread second([&] { second_entered.set_value(); injector->stop(); second_returned = true; });
            second_started.wait();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            check(!second_returned && !injector->cleanup_status().thread_joined,
                  "concurrent stop cannot return while the original release and join are pending");
            allow_release.set_value();
            first.join();
            second.join();
            check(second_returned && injector->cleanup_status().complete(),
                  "both stop callers observe the same actually joined cleanup result");
        }
    }
    desktop_switch_recovery(us_layout_provider);
    std::cout << "keyboard failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
