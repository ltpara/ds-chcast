#pragma once

// Server-side input injection.
//
// The wire format is platform neutral (chast/protocol.h): pointer coordinates
// in virtual-desktop pixels and keys as USB HID usages. This layer is the
// Windows end of it: it maps a usage's physical scan position through the
// foreground layout and injects the resulting virtual key, allowing the host
// layout and IME to interpret the key.
//
// Input arrives on an MsQuic callback thread, so submit() only enqueues; one
// injection thread applies the events in order. That keeps SendInput on a
// single thread and lets the network callback return promptly.
//
// Injection is subject to UIPI: a lower-integrity process cannot inject into a
// higher one, and events sent while the thread is attached to a desktop that
// does not receive input (UAC, lock screen) are discarded by the OS. Both show
// up as `failed` in Stats, not as an error the session has to handle. The
// injection thread follows the input desktop where its process may open it.

#include <windows.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "chast/protocol.h"

namespace chast {

// Maps a usage id from HID usage page 0x07 to a PS/2 set 1 scan code. Returns
// false for usages the table does not carry (media keys live on another page,
// and Pause needs its E1 prefix, which SendInput cannot express as a scan
// code).
bool hid_to_scancode(uint16_t hid_usage, uint16_t& scan_code, bool& extended);

// Reverse mapping for the native viewer hook. Zero means unsupported. Pause
// is identified by virtual key because its E1 sequence is not a set-1 key.
uint16_t windows_key_to_hid(uint32_t virtual_key, uint32_t scan_code, bool extended);
bool make_keyboard_input(uint16_t usage, bool down, INPUT& input);
// Explicit-layout variant for deterministic mapping checks.
bool make_keyboard_input(uint16_t usage, bool down, INPUT& input, HKL layout);
// Raw scan-code representation retained for low-level diagnostics/tests.
bool make_scancode_input(uint16_t usage, bool down, INPUT& input);
// Legacy keyboard mode injects a named virtual key instead of a scan code.
// Windows resolves it against the host layout; extended keys keep their
// navigation behavior. VK_PACKET and VK_PROCESSKEY are rejected because they
// only make sense with data this path does not carry.
bool make_legacy_keyboard_input(uint16_t virtual_key, bool down, INPUT& input);
inline constexpr ULONG_PTR kInputInjectionTag = 0x43484153u;

// Modifier bit (see chast/protocol.h) for a HID usage, or 0 when the usage is
// not one of the eight modifier keys.
uint16_t modifier_bit_for_usage(uint16_t hid_usage);
// The same bitmap for a Windows virtual key, including the side-less
// VK_SHIFT/VK_CONTROL/VK_MENU forms a hook can report.
uint16_t modifier_bit_for_vk(uint16_t virtual_key);

struct InputStats {
    uint64_t applied = 0;
    uint64_t rejected = 0;  // unknown key or malformed event
    uint64_t failed = 0;    // API rejected the effect or preflight vetoed it
    uint64_t dropped = 0;   // queue overflow, including work discarded for release
    uint64_t lock_toggles = 0;  // temporary lock adjustments and restoration
};

struct InputCleanupStatus {
    bool thread_joined = false;
    bool effects_known = true;
    size_t held_keys = 0;
    uint16_t held_buttons = 0;
    size_t touch_contacts = 0;
    bool pen_down = false;
    bool fallback_pointer = false;
    // Desktops whose held input was left behind by a desktop switch and has
    // not been released there yet. Held input belongs to the desktop it was
    // pressed on, so the current desktop being clean proves nothing about it;
    // it is released when injection is back on that desktop.
    uint64_t abandoned_desktop_states = 0;
    // Abandoned desktop states later released on their own desktop.
    uint64_t recovered_desktop_states = 0;
    uint64_t release_attempts = 0;
    uint64_t failed_release_attempts = 0;

    bool complete() const {
        return thread_joined && effects_known && held_keys == 0 && held_buttons == 0 &&
            touch_contacts == 0 && !pen_down && !fallback_pointer && abandoned_desktop_states == 0;
    }
};

// A concrete OS input call, captured before crossing the API boundary. A
// safety-sensitive observer can persist this intent before allowing injection
// and later reconcile its result. The vectors contain exactly the payload
// passed to the corresponding Windows API.
enum class InputSideEffectApi : uint8_t {
    SendInput,
    InjectTouchInput,
    InjectSyntheticPointerInput,
};

struct InputSideEffectIntent {
    uint64_t sequence = 0;
    InputSideEffectApi api = InputSideEffectApi::SendInput;
    bool cleanup = false; // set only by the original injector's retirement path
    size_t cleanup_records_required = 0;
    // Name of the WinSta0 desktop to which the injector thread is attached
    // when this API call is prepared. Safety-sensitive journals use it to
    // prevent recovery from releasing old-desktop state on a new desktop.
    std::string input_desktop_name;
    std::vector<INPUT> inputs;
    std::vector<POINTER_TOUCH_INFO> touch_contacts;
    std::vector<POINTER_TYPE_INFO> pointer_inputs;
};

struct InputSideEffectResult {
    uint64_t sequence = 0;
    InputSideEffectApi api = InputSideEffectApi::SendInput;
    // The raw API return value: SendInput's inserted count, or the BOOL value
    // returned by the touch/pen injection API (normalized to 0 or 1).
    uint32_t return_value = 0;
    uint32_t last_error = 0;
    bool api_succeeded = false;
};

struct InputSideEffectObserver {
    // Called synchronously on the injector thread before the OS API. For a
    // safety-sensitive journal, true must mean the intent has been durably
    // recorded; false/throw vetoes injection and permanently closes ordinary
    // input. The original owner may subsequently reconcile cleanup only.
    std::function<bool(const InputSideEffectIntent&)> prepare;
    // Called after the OS API with its exact result. false/throw means the
    // result could not be committed/acknowledged; the prepare record remains
    // unresolved and ordinary input stays closed. This callback
    // does not itself provide durable storage or crash recovery.
    std::function<bool(const InputSideEffectResult&)> complete;
    // Called on the original release thread (or joined owner's desktop retry).
    // True proves this exact sequence was vetoed or its original result saved,
    // under durable retirement. It never authorizes ordinary input again.
    std::function<bool(uint64_t)> recover_cleanup;
};

struct DryRunInputApiResult {
    uint32_t return_value = 0;
    uint32_t last_error = 0;
};

// Test seam used only when create() is called with dry_run=true. A zero return
// value simulates an API rejection without injecting into the real desktop.
using DryRunInputApiResultProvider =
    std::function<DryRunInputApiResult(const InputSideEffectIntent&)>;

// Test seam used only with dry_run=true: returns the name of the desktop that
// currently receives input, replacing the real OpenInputDesktop/
// SetThreadDesktop follow. Lets tests drive desktop switches (UAC, lock
// screen) without touching the real desktop. Called on the injection thread
// or on the short-lived retry thread of retry_abandoned_release().
using DryRunInputDesktopProvider = std::function<std::string()>;

class InputInjector {
public:
    // Starts the injection thread. Fails only when the thread cannot start.
    // With `dry_run` the whole path runs (HID mapping, coordinate conversion,
    // held-key bookkeeping, counters) but SendInput is not called, so a
    // loopback test can exercise it without moving the real pointer or typing
    // into the focused window.
    // An optional dry-run observer receives each OS input in injection order
    // on the worker thread; it must outlive stop(). Ignored for live input.
    // Optional providers pin the host layout and IME-open state for tests.
    static std::unique_ptr<InputInjector> create(bool dry_run, std::string* error,
        std::function<void(const INPUT&)> dry_run_observer = {},
        std::function<HKL()> keyboard_layout_provider = {},
        std::function<bool()> ime_open_provider = {},
        std::function<void(const char*)> release_trace_observer = {},
        InputSideEffectObserver side_effect_observer = {},
        DryRunInputApiResultProvider dry_run_api_result_provider = {},
        DryRunInputDesktopProvider dry_run_desktop_provider = {});

    ~InputInjector();
    InputInjector(const InputInjector&) = delete;
    InputInjector& operator=(const InputInjector&) = delete;

    // Queues one event. Never blocks: when the queue is full the event is
    // dropped and counted, which is the right trade for a pointer stream that
    // is already stale at that point.
    void submit(const InputEvent& event);

    // Queues one event and blocks until the injection thread has attempted it.
    // This lets an authorization lease cover the actual SendInput boundary;
    // false means the event was rejected before entering the queue. Do not call
    // from the injection thread or its dry-run observer.
    bool submit_and_wait(const InputEvent& event);

    // Queues a block of composed text (protocol v36). The injection thread
    // types it as Unicode, so it lands as the viewer sent it regardless of the
    // host keyboard layout. Invalid text (see valid_text_input()) is rejected
    // and counted instead of queued. Same non-blocking queue and drop policy
    // as submit().
    void submit_text(const std::string& text);

    // Queues a release of everything held so far. It lands behind the events
    // already submitted and ahead of anything later, so a burst of pointer
    // moves cannot be applied after the viewer has given up control. A full
    // queue is discarded to reserve space for this release.
    void release_held();

    // Releases every key and button this injector is holding down, then stops
    // the thread. Called on teardown so a disconnect cannot leave a modifier
    // stuck on the host.
    void stop();

    InputStats stats() const;
    // A joined thread alone does not prove that the OS released its effects.
    // Failed releases and unacknowledged side effects remain visible here.
    InputCleanupStatus cleanup_status() const;

    // After stop(): retries input a desktop switch left on another desktop.
    // A short-lived thread attaches to the current input desktop and, when
    // that is a desktop with abandoned state, releases it there with the same
    // side-effect observer and API checks as the injection thread. Nothing is
    // released on any other desktop, and nothing is attempted while the
    // injector runs (its own thread retries on the switch back), after an
    // unknown observer result, or when no desktop state was abandoned.
    // Serialized with stop() and other retries. Returns the resulting status.
    InputCleanupStatus retry_abandoned_release();

private:
    InputInjector() = default;

    void run();
    void apply(const InputEvent& event);
    // Types composed text as Unicode. '\n' and '\t' become Return and Tab,
    // '\r' is skipped (viewers send CRLF pairs), and every other code point
    // is injected with KEYEVENTF_UNICODE, surrogates paired as one character.
    void apply_text(const std::string& text);
    // Brings held modifiers in line with the bitmap the peer reported.
    // `legacy` selects the injection mechanism for modifiers it has to press;
    // a held modifier is always lifted the way it was pressed.
    void sync_modifiers(uint16_t reported, bool legacy = false);
    // Temporarily reconciles the selected lock bits. Returns bits changed,
    // so apply() can restore the host's state after the key was injected.
    uint16_t sync_locks(uint16_t reported, uint16_t mask);
    bool lock_state(uint16_t bit);
    void apply_mouse(const MouseEvent& event);
    void apply_key(const KeyEvent& event);
    void apply_legacy_key(const LegacyKeyEvent& event);
    // Touch goes through Windows' touch injection, which takes a frame
    // containing every active contact; the injector keeps the active set and
    // rebuilds the frame on each event. When touch injection cannot start
    // (a session without the required desktop access), the first contact is
    // emulated as a left-button drag so the desktop stays usable.
    void apply_touch(const TouchEvent& event);
    // A pen is one synthetic pointer device (Windows 10 1809+), loaded
    // dynamically so the host still starts on older builds; without it the
    // pen falls back to a left-button drag as well.
    void apply_pen(const PenEvent& event);
    bool ensure_touch_available();
    bool ensure_pen_available();
    void apply_touch_fallback(const TouchEvent& event);
    void apply_pen_fallback(const PenEvent& event);
    void release_touch_contacts();
    void release_pen();
    // Emulated pointer used when the real injection API is unavailable.
    // Only one contact is tracked; additional contacts are ignored until it
    // lifts.
    enum class FallbackPointer : uint8_t { None, Touch, Pen };
    FallbackPointer fallback_pointer_ = FallbackPointer::None;
    uint8_t fallback_contact_ = 0;
    void release_fallback_pointer();
    void release_all();
    bool has_held_input() const;
    void release_for_cleanup();
    void publish_cleanup();
    UINT send(const INPUT& input);
    // Returns false if the observer rejected the intent or threw. In that
    // case the OS API was not called. A failed completion acknowledgement is
    // distinct: the API was called, but its durable result is unknown.
    bool prepare_side_effect(InputSideEffectIntent& intent);
    void complete_side_effect(const InputSideEffectIntent& intent,
                              uint32_t return_value, uint32_t last_error,
                              bool api_succeeded);
    HKL keyboard_layout() const;
    bool keyboard_ime_open() const;
    // Moves the injection thread onto the desktop that currently receives
    // input, at most every 250 ms or immediately after SendInput rejected an
    // event. Held keys and buttons do not travel between desktops: an actual
    // switch sets them aside for the desktop they were pressed on (see
    // enter_desktop()).
    void follow_input_desktop_if_due();
    // Attaches the calling thread to the input desktop (or asks the dry-run
    // provider) and reports its name; false when it cannot be followed.
    bool attach_input_desktop(std::string& name, bool& switched);
    // Records that the calling thread now injects into `name`. A change sets
    // the held state aside for the previous desktop, and releases state set
    // aside earlier for `name`, which is the only desktop it can be lifted on.
    void enter_desktop(const std::string& name, bool switched, bool stopped_retry = false);
    void abandon_current_desktop_state();
    void recover_desktop_state(const std::string& name, bool stopped_retry = false);
    void retry_on_input_desktop();

    bool dry_run_ = false;
    std::function<void(const INPUT&)> dry_run_observer_;
    std::function<void(const char*)> release_trace_observer_;
    std::function<HKL()> keyboard_layout_provider_;
    std::function<bool()> ime_open_provider_;
    InputSideEffectObserver side_effect_observer_;
    DryRunInputApiResultProvider dry_run_api_result_provider_;
    uint64_t side_effect_sequence_ = 0;
    bool side_effect_observer_failed_ = false;
    bool side_effect_state_unknown_ = false;
    bool ordinary_input_closed_ = false;
    bool retirement_cleanup_ = false;
    // Per logical queued item; all constituent OS calls must succeed before
    // submit_and_wait() reports success.
    uint32_t operation_side_effect_count_ = 0;
    bool operation_side_effects_succeeded_ = true;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    struct Pending {
        bool release = false;
        bool has_text = false;
        InputEvent event;
        std::string text;
        std::shared_ptr<std::promise<bool>> completion;
    };
    std::deque<Pending> queue_;
    bool stopping_ = false;
    std::mutex stop_mutex_;
    std::thread thread_;

    // Owned by the injection thread.
    uint16_t held_buttons_ = 0;
    struct HeldKey {
        uint16_t usage = 0;
        bool legacy = false;
        uint16_t virtual_key = 0;
        bool scan_code = false;
        std::chrono::steady_clock::time_point last_down;
    };
    // Keys currently down, in press order, so release_all lifts them in
    // reverse. HID usage distinguishes left/right keys and Pause's fallback.
    std::deque<HeldKey> held_keys_;
    // Exact accepted keyboard downs, including Unicode/text taps. Capacity is
    // acquired before SendInput, so success cannot lose ownership on allocation.
    std::vector<INPUT> raw_held_keys_;
    uint64_t recovered_desktop_states_ = 0;
    uint64_t cleanup_release_attempts_ = 0;
    uint64_t cleanup_failed_release_attempts_ = 0;
    InputCleanupStatus cleanup_status_; // protected by stats_mutex_

    enum class DeviceState : uint8_t { Unknown, Ready, Unavailable };
    DeviceState touch_state_ = DeviceState::Unknown;
    DeviceState pen_state_ = DeviceState::Unknown;
    struct TouchSlot {
        bool used = false;
        int32_t x = 0;
        int32_t y = 0;
        uint16_t pressure = 0;
    };
    // Contacts the host currently holds down, addressed by protocol slot. A
    // frame sent to InjectTouchInput must repeat every one of them.
    std::array<TouchSlot, kMaxTouchContacts> touch_slots_{};
    bool pen_down_ = false;
    int32_t pen_x_ = 0;
    int32_t pen_y_ = 0;
    uint16_t pen_pressure_ = 0;
    uint8_t pen_flags_ = 0;
    int16_t pen_tilt_x_ = 0;
    int16_t pen_tilt_y_ = 0;

    // Held input a desktop switch left on another desktop, keyed by the
    // desktop name. At most one entry per desktop; an empty name (unreadable
    // desktop) is never matched, so its state stays unresolved.
    struct DesktopState {
        std::string desktop;
        uint16_t buttons = 0;
        std::deque<HeldKey> keys;
        std::vector<INPUT> raw_keys;
        std::array<TouchSlot, kMaxTouchContacts> touch{};
        bool pen_down = false;
        int32_t pen_x = 0;
        int32_t pen_y = 0;
        uint16_t pen_pressure = 0;
        uint8_t pen_flags = 0;
        int16_t pen_tilt_x = 0;
        int16_t pen_tilt_y = 0;
        FallbackPointer fallback = FallbackPointer::None;
        uint8_t fallback_contact = 0;
    };
    std::vector<DesktopState> abandoned_;
    // The desktop the owning thread injects into; set on the first follow.
    std::string attached_desktop_;
    bool desktop_known_ = false;
    DryRunInputDesktopProvider dry_run_desktop_provider_;

    // CreateSyntheticPointerDevice and friends appeared in Windows 10 1809,
    // so they are resolved at runtime instead of becoming a load-time
    // dependency of the whole host.
    using CreatePointerDeviceFn =
        void* (WINAPI*)(POINTER_INPUT_TYPE, ULONG, POINTER_FEEDBACK_MODE);
    using InjectPointerInputFn = BOOL(WINAPI*)(void*, const POINTER_TYPE_INFO*, UINT32);
    using DestroyPointerDeviceFn = void(WINAPI*)(void*);
    CreatePointerDeviceFn create_pointer_device_ = nullptr;
    InjectPointerInputFn inject_pointer_input_ = nullptr;
    DestroyPointerDeviceFn destroy_pointer_device_ = nullptr;
    void* pen_device_ = nullptr;

    // Refreshed from the foreground input queue before affected keys, then
    // updated only on successful injection. Dry runs start at zero.
    bool locks_seeded_ = false;
    uint16_t host_locks_ = 0;
    // Started due so the first event checks the desktop before injecting.
    bool desktop_check_due_ = true;
    std::chrono::steady_clock::time_point last_desktop_follow_{};

    mutable std::mutex stats_mutex_;
    InputStats stats_;
};

}  // namespace chast
