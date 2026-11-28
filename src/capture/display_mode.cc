#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "chast/display_mode.h"
#include "chast/display_mode_guard.h"

#include <algorithm>
#include <string>

namespace chast {

namespace {

enum class TargetState { Match, Missing, Changed };

bool same_identity(const DisplayInfo& a, const DisplayInfo& b) {
    return a.device_name == b.device_name &&
        a.adapter_luid.HighPart == b.adapter_luid.HighPart &&
        a.adapter_luid.LowPart == b.adapter_luid.LowPart;
}
TargetState target_state(IDisplayModeBackend& backend, const DisplayInfo& expected) {
    TargetState state = TargetState::Missing;
    for (const auto& current : backend.displays()) {
        if (current.device_name != expected.device_name) continue;
        if (state != TargetState::Missing) return TargetState::Changed;
        state = same_identity(current, expected) &&
            current.rotation_degrees == expected.rotation_degrees
            ? TargetState::Match : TargetState::Changed;
    }
    return state;
}
bool require_target(IDisplayModeBackend& backend, const DisplayInfo& expected, std::string* error) {
    const auto state = target_state(backend, expected);
    if (state == TargetState::Match) return true;
    if (error) *error = state == TargetState::Missing
        ? "the display is unavailable" : "the display identity or orientation changed";
    return false;
}
// Compare only documented, present fields. Padding and dmDriverExtra are not
// identity. Layout changes belong to the operator even if pixel size is equal.
bool same_layout(const DEVMODEW& a, const DEVMODEW& b) {
    constexpr DWORD fields = DM_POSITION | DM_DISPLAYORIENTATION | DM_BITSPERPEL |
        DM_DISPLAYFLAGS | DM_DISPLAYFIXEDOUTPUT;
    if ((a.dmFields & fields) != (b.dmFields & fields)) return false;
    return (!(a.dmFields & DM_POSITION) ||
            (a.dmPosition.x == b.dmPosition.x && a.dmPosition.y == b.dmPosition.y)) &&
        (!(a.dmFields & DM_DISPLAYORIENTATION) || a.dmDisplayOrientation == b.dmDisplayOrientation) &&
        (!(a.dmFields & DM_BITSPERPEL) || a.dmBitsPerPel == b.dmBitsPerPel) &&
        (!(a.dmFields & DM_DISPLAYFLAGS) || a.dmDisplayFlags == b.dmDisplayFlags) &&
        (!(a.dmFields & DM_DISPLAYFIXEDOUTPUT) || a.dmDisplayFixedOutput == b.dmDisplayFixedOutput);
}
bool same_mode(const DEVMODEW& a, const DEVMODEW& b) {
    return same_layout(a, b) && a.dmPelsWidth == b.dmPelsWidth &&
        a.dmPelsHeight == b.dmPelsHeight && a.dmDisplayFrequency == b.dmDisplayFrequency;
}

std::string win32_error(const char* call) {
    return std::string(call) + " failed with error " + std::to_string(GetLastError());
}

const char* change_result_name(LONG result) {
    switch (result) {
        case DISP_CHANGE_SUCCESSFUL:
            return "DISP_CHANGE_SUCCESSFUL";
        case DISP_CHANGE_RESTART:
            return "DISP_CHANGE_RESTART";
        case DISP_CHANGE_FAILED:
            return "DISP_CHANGE_FAILED";
        case DISP_CHANGE_BADMODE:
            return "DISP_CHANGE_BADMODE";
        case DISP_CHANGE_NOTUPDATED:
            return "DISP_CHANGE_NOTUPDATED";
        case DISP_CHANGE_BADFLAGS:
            return "DISP_CHANGE_BADFLAGS";
        case DISP_CHANGE_BADPARAM:
            return "DISP_CHANGE_BADPARAM";
        case DISP_CHANGE_BADDUALVIEW:
            return "DISP_CHANGE_BADDUALVIEW";
        default:
            return "an unknown result";
    }
}

class Win32DisplayModeBackend final : public IDisplayModeBackend {
public:
    std::vector<DisplayInfo> displays() override { return enumerate_displays(); }
    bool query(const std::wstring& device, DWORD index, DEVMODEW& mode, std::string* error) override {
        mode = {};
        mode.dmSize = sizeof(mode);
        if (::EnumDisplaySettingsExW(device.c_str(), index, &mode, 0)) return true;
        if (error) *error = win32_error("EnumDisplaySettingsExW");
        return false;
    }
    bool change(const std::wstring& device, const DEVMODEW& mode, std::string* error) override {
        DEVMODEW next = mode;
        const LONG result = ::ChangeDisplaySettingsExW(device.c_str(), &next, nullptr, 0, nullptr);
        if (result == DISP_CHANGE_SUCCESSFUL) return true;
        if (error) *error = std::string("ChangeDisplaySettingsExW returned ") + change_result_name(result);
        return false;
    }
};
std::shared_ptr<IDisplayModeBackend> default_backend() {
    static const auto backend = std::make_shared<Win32DisplayModeBackend>();
    return backend;
}
bool query_current(IDisplayModeBackend& backend, const std::wstring& device_name,
                   DEVMODEW& mode, std::string* error) {
    return backend.query(device_name, ENUM_CURRENT_SETTINGS, mode, error);
}
bool change_mode(IDisplayModeBackend& backend, const std::wstring& device_name,
                 DEVMODEW mode, std::string* error) {
    // This operation owns size/rate only, never reapply an old position or orientation.
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
    return backend.change(device_name, mode, error);
}

DisplayMode desktop_mode(const DEVMODEW& mode) {
    DisplayMode out;
    out.width = static_cast<uint16_t>(mode.dmPelsWidth);
    out.height = static_cast<uint16_t>(mode.dmPelsHeight);
    out.refresh_hz = static_cast<uint16_t>(mode.dmDisplayFrequency);
    return out;
}

}  // namespace

struct DisplayModeChange::Impl {
    std::shared_ptr<IDisplayModeBackend> backend;
    DisplayModeGuardFactory guard_factory;
    std::unique_ptr<IDisplayModeGuard> guard;
    bool saved = false, applied = false;
    DisplayInfo target;
    DEVMODEW original{}, last_applied{};
    DisplayMode applied_mode;
    void clear() {
        if (guard) guard->disarm();
        guard.reset();
        saved = applied = false;
        target = {}; original = {}; last_applied = {}; applied_mode = {};
    }
    bool protect(const DEVMODEW& current, const DEVMODEW* next, std::string* error) {
        if (!guard_factory) return true;
        DisplayModeSnapshot snapshot{target, original, current, next ? *next : DEVMODEW{}, next != nullptr};
        if (!guard) guard = guard_factory(snapshot, error);
        else if (!guard->update(snapshot, error)) { guard.reset(); return false; }
        return guard != nullptr;
    }
};

DisplayModeChange::DisplayModeChange(std::shared_ptr<IDisplayModeBackend> backend, DisplayModeGuardFactory guard)
    : impl_(std::make_unique<Impl>()) {
    impl_->guard_factory = guard ? std::move(guard) : backend ? DisplayModeGuardFactory{} : make_display_mode_guard;
    impl_->backend = backend ? std::move(backend) : default_backend();
}
DisplayModeChange::~DisplayModeChange() = default;

std::vector<DisplayMode> list_display_modes(const DisplayInfo& display, std::string* error,
                                           std::shared_ptr<IDisplayModeBackend> backend) {
    if (!backend) backend = default_backend();
    if (error) error->clear();
    std::vector<DisplayMode> modes;
    if (display.device_name.empty()) {
        if (error) {
            *error = "the display has no device name";
        }
        return modes;
    }
    DEVMODEW current{};
    if (!require_target(*backend, display, error) || !query_current(*backend, display.device_name, current, error) ||
        !require_target(*backend, display, error)) {
        return modes;
    }
    // flags 0 enumerates modes in the current orientation, already in desktop space.
    const UINT current_width = current.dmPelsWidth;
    const UINT current_height = current.dmPelsHeight;
    const UINT current_refresh = current.dmDisplayFrequency;
    bool current_marked = false;

    for (DWORD index = 0; modes.size() < kMaxListedDisplayModes; ++index) {
        DEVMODEW native{};
        native.dmSize = sizeof(native);
        if (!backend->query(display.device_name, index, native, nullptr)) {
            break;
        }
        if (native.dmBitsPerPel != 32 || (native.dmDisplayFlags & DM_INTERLACED) != 0) {
            continue;
        }
        if (native.dmPelsWidth == 0 || native.dmPelsHeight == 0 || native.dmPelsWidth > 16384 ||
            native.dmPelsHeight > 16384) {
            continue;
        }
        if (native.dmDisplayFrequency < 1 || native.dmDisplayFrequency > 1000) {
            continue;
        }
        DisplayMode mode = desktop_mode(native);
        const bool duplicate = std::any_of(modes.begin(), modes.end(), [&](const DisplayMode& m) {
            return m.width == mode.width && m.height == mode.height &&
                   m.refresh_hz == mode.refresh_hz;
        });
        if (duplicate) {
            continue;
        }
        // A driver that reports 0 Hz as the active rate does not identify one
        // of its own modes; the fastest entry of that size is the one it runs.
        if (!current_marked && mode.width == current_width && mode.height == current_height &&
            (current_refresh == 0 || mode.refresh_hz == current_refresh)) {
            mode.current = true;
            current_marked = true;
        }
        modes.push_back(mode);
    }

    std::sort(modes.begin(), modes.end(), [](const DisplayMode& a, const DisplayMode& b) {
        const uint32_t area_a = static_cast<uint32_t>(a.width) * a.height;
        const uint32_t area_b = static_cast<uint32_t>(b.width) * b.height;
        if (area_a != area_b) {
            return area_a > area_b;
        }
        if (a.width != b.width) {
            return a.width > b.width;
        }
        if (a.refresh_hz != b.refresh_hz) {
            return a.refresh_hz > b.refresh_hz;
        }
        return a.height > b.height;
    });
    DEVMODEW after{};
    if (!require_target(*backend, display, error) || !query_current(*backend, display.device_name, after, error) ||
        !require_target(*backend, display, error)) return {};
    if (!same_mode(current, after)) {
        if (error) *error = "the display mode changed during enumeration";
        return {};
    }
    if (modes.empty() && error) {
        *error = "the display reports no usable modes";
    }
    return modes;
}

bool DisplayModeChange::save(const DisplayInfo& display, std::string* error) {
    if (error) error->clear();
    if (display.device_name.empty()) {
        if (error) *error = "the display has no device name";
        return false;
    }
    if (impl_->applied && !same_identity(impl_->target, display)) {
        if (error) *error = "restore the previous display before saving another";
        return false;
    }
    DEVMODEW current{};
    if (!require_target(*impl_->backend, display, error) || !query_current(*impl_->backend, display.device_name, current, error) ||
        !require_target(*impl_->backend, display, error)) return false;
    if (impl_->applied && same_mode(current, impl_->last_applied) &&
        impl_->target.rotation_degrees == display.rotation_degrees) return true;
    // A fresh explicit choice after an external edit takes that edit as its
    // baseline; the previous original no longer belongs to this session.
    impl_->clear();
    impl_->saved = true;
    impl_->target = display;
    impl_->original = current;
    return true;
}

bool DisplayModeChange::apply(const DisplayMode& mode, std::string* error, bool* changed) {
    if (changed) *changed = false;
    if (error) error->clear();
    if (!impl_->saved) {
        if (error) *error = "no display mode was saved";
        return false;
    }
    if (!mode.width || !mode.height || mode.width > 16384 || mode.height > 16384 ||
        !mode.refresh_hz || mode.refresh_hz > 1000) {
        if (error) *error = "invalid display mode dimensions or refresh rate";
        return false;
    }
    auto target_valid = [&] {
        const auto state = target_state(*impl_->backend, impl_->target);
        if (state == TargetState::Match) return true;
        if (error) *error = state == TargetState::Missing ? "the display is unavailable" :
            "the display identity or orientation changed; refresh before applying";
        if (state == TargetState::Changed) impl_->clear();
        return false;
    };
    DEVMODEW current{};
    if (!target_valid() || !query_current(*impl_->backend, impl_->target.device_name, current, error) ||
        !target_valid()) return false;
    if (!same_mode(current, impl_->applied ? impl_->last_applied : impl_->original)) {
        impl_->clear();
        if (error) *error = "the display mode or layout changed; refresh before applying";
        return false;
    }
    DEVMODEW next = current;
    next.dmPelsWidth = mode.width;
    next.dmPelsHeight = mode.height;
    next.dmDisplayFrequency = mode.refresh_hz;
    if (!impl_->protect(current, &next, error)) return false;
    DEVMODEW before_write{};
    if (!target_valid() || !query_current(*impl_->backend, impl_->target.device_name, before_write, error) ||
        !target_valid()) return false;
    if (!same_mode(current, before_write)) {
        impl_->clear();
        if (error) *error = "the display changed while arming recovery";
        return false;
    }
    if (!change_mode(*impl_->backend, impl_->target.device_name, next, error)) {
        if (!impl_->applied) {
            if (impl_->guard) impl_->guard->disarm();
            impl_->guard.reset();
        } else {
            std::string ignored;
            impl_->protect(current, nullptr, &ignored);
        }
        return false;
    }
    if (changed) *changed = true;

    // Keep a recovery obligation even if the driver cannot be read immediately.
    // An eventual restore still rechecks identity, layout and the expected mode.
    impl_->applied = true;
    impl_->last_applied = next;
    impl_->applied_mode = desktop_mode(next);
    impl_->applied_mode.current = true;
    DEVMODEW actual{};
    const bool observed = query_current(*impl_->backend, impl_->target.device_name, actual, error);
    if (!target_valid()) return false;
    if (!observed) return false;
    if (!same_layout(current, actual)) {
        impl_->clear();
        if (error) *error = "the display layout changed during mode application";
        return false;
    }
    // Drivers may choose a nearby size/rate. Ownership follows the actual mode.
    impl_->last_applied = actual;
    impl_->applied_mode = desktop_mode(actual);
    impl_->applied_mode.current = true;
    return impl_->protect(actual, nullptr, error);
}

ModeRestore DisplayModeChange::restore(std::string* error) {
    if (error) error->clear();
    if (!impl_->applied) {
        impl_->clear();
        return ModeRestore::None;
    }
    auto target_valid = [&] {
        const auto state = target_state(*impl_->backend, impl_->target);
        if (state == TargetState::Changed) impl_->clear();
        if (state == TargetState::Missing && error) *error = "the display is unavailable";
        return state;
    };
    auto state = target_valid();
    if (state != TargetState::Match) return state == TargetState::Missing ? ModeRestore::Failed : ModeRestore::Skipped;
    DEVMODEW current{};
    if (!query_current(*impl_->backend, impl_->target.device_name, current, error)) return ModeRestore::Failed;
    state = target_valid();
    if (state != TargetState::Match) return state == TargetState::Missing ? ModeRestore::Failed : ModeRestore::Skipped;
    if (!same_mode(current, impl_->last_applied)) {
        impl_->clear();
        return ModeRestore::Skipped;
    }
    DEVMODEW next = current;
    next.dmPelsWidth = impl_->original.dmPelsWidth;
    next.dmPelsHeight = impl_->original.dmPelsHeight;
    next.dmDisplayFrequency = impl_->original.dmDisplayFrequency;
    if (!impl_->protect(current, &next, error)) return ModeRestore::Failed;
    DEVMODEW before_write{};
    if (!query_current(*impl_->backend, impl_->target.device_name, before_write, error)) return ModeRestore::Failed;
    state = target_valid();
    if (state != TargetState::Match) return state == TargetState::Missing ? ModeRestore::Failed : ModeRestore::Skipped;
    if (!same_mode(current, before_write)) { impl_->clear(); return ModeRestore::Skipped; }
    if (!change_mode(*impl_->backend, impl_->target.device_name, next, error)) return ModeRestore::Failed;
    DEVMODEW actual{};
    const bool observed = query_current(*impl_->backend, impl_->target.device_name, actual, error);
    state = target_valid();
    if (state != TargetState::Match) return state == TargetState::Missing ? ModeRestore::Failed : ModeRestore::Skipped;
    if (!observed) return ModeRestore::Failed;
    if (!same_layout(current, actual)) {
        impl_->clear();
        return ModeRestore::Skipped;
    }
    if (!same_mode(actual, next)) {
        impl_->last_applied = actual;
        impl_->applied_mode = desktop_mode(actual);
        impl_->applied_mode.current = true;
        std::string guard_error;
        if (!impl_->protect(actual, nullptr, &guard_error)) {
            if (error) *error = guard_error;
            return ModeRestore::Failed;
        }
        if (error) *error = "the driver did not restore the saved mode";
        return ModeRestore::Failed;
    }
    impl_->clear();
    return ModeRestore::Restored;
}

bool DisplayModeChange::active() const {
    return impl_->applied;
}

bool DisplayModeChange::has_saved() const {
    return impl_->saved;
}

const std::wstring& DisplayModeChange::device_name() const {
    return impl_->target.device_name;
}

bool DisplayModeChange::targets(const DisplayInfo& display) const {
    return impl_->saved && same_identity(impl_->target, display);
}

DisplayMode DisplayModeChange::applied_mode() const {
    return impl_->applied_mode;
}

bool valid_display_mode_snapshot(const DisplayModeSnapshot& snapshot) {
    const auto valid = [](const DEVMODEW& mode) {
        constexpr DWORD dimensions = DM_PELSWIDTH | DM_PELSHEIGHT;
        return mode.dmSize == sizeof(DEVMODEW) && mode.dmDriverExtra == 0 &&
            (mode.dmFields & dimensions) == dimensions && mode.dmPelsWidth && mode.dmPelsWidth <= 16384 &&
            mode.dmPelsHeight && mode.dmPelsHeight <= 16384 && mode.dmDisplayFrequency <= 1000;
    };
    return !snapshot.target.device_name.empty() && snapshot.target.device_name.size() < 256 &&
        snapshot.target.device_name.find(L'\0') == std::wstring::npos &&
        (snapshot.target.rotation_degrees == 0 || snapshot.target.rotation_degrees == 90 ||
         snapshot.target.rotation_degrees == 180 || snapshot.target.rotation_degrees == 270) &&
        valid(snapshot.original) && valid(snapshot.expected) && same_layout(snapshot.original, snapshot.expected) &&
        (!snapshot.has_pending || (valid(snapshot.pending) && same_layout(snapshot.expected, snapshot.pending)));
}

ModeRestore DisplayModeChange::recover(DisplayModeSnapshot& snapshot,
                                       std::shared_ptr<IDisplayModeBackend> backend, std::string* error) {
    if (!valid_display_mode_snapshot(snapshot)) {
        if (error) *error = "invalid display mode recovery snapshot";
        return ModeRestore::Skipped;
    }
    if (!backend) backend = default_backend();
    auto state = target_state(*backend, snapshot.target);
    if (state == TargetState::Changed) return ModeRestore::Skipped;
    if (state == TargetState::Missing) {
        if (error) *error = "the display is unavailable";
        return ModeRestore::Failed;
    }
    DEVMODEW current{};
    if (!query_current(*backend, snapshot.target.device_name, current, error)) return ModeRestore::Failed;
    state = target_state(*backend, snapshot.target);
    if (state != TargetState::Match) return state == TargetState::Missing ? ModeRestore::Failed : ModeRestore::Skipped;
    if (same_mode(current, snapshot.original)) return ModeRestore::Restored;
    if (!same_mode(current, snapshot.expected) &&
        !(snapshot.has_pending && same_mode(current, snapshot.pending))) return ModeRestore::Skipped;
    DisplayModeChange recovery(backend);
    recovery.impl_->saved = recovery.impl_->applied = true;
    recovery.impl_->target = snapshot.target;
    recovery.impl_->original = snapshot.original;
    recovery.impl_->last_applied = current;
    const auto result = recovery.restore(error);
    if (result == ModeRestore::Failed) {
        snapshot.expected = recovery.impl_->last_applied;
        snapshot.pending = snapshot.original;
        snapshot.has_pending = true;
    }
    return result;
}

}  // namespace chast
