#define NOMINMAX
#include "chast/wallpaper.h"
#include "chast/block_input.h"
#include "chast/control_cleanup_journal.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <vector>

#ifndef SPI_GETDESKTOPWALLPAPER
#define SPI_GETDESKTOPWALLPAPER 0x002B
#endif

namespace chast {
namespace {
void native_api(const WallpaperIntent& intent, std::vector<wchar_t>& buffer, WallpaperApiReturn& out) {
    SetLastError(ERROR_SUCCESS);
    if (intent.api == WallpaperApi::Capture || intent.api == WallpaperApi::QueryCurrent) {
        const BOOL result = SystemParametersInfoW(SPI_GETDESKTOPWALLPAPER,
            static_cast<UINT>(buffer.size()), buffer.data(), 0);
        out.value = static_cast<uint32_t>(result); out.last_error = result ? ERROR_SUCCESS : GetLastError();
        if (result) {
            const auto end = std::find(buffer.begin(), buffer.end(), L'\0');
            if (end == buffer.end()) throw std::runtime_error("unterminated wallpaper API output");
            out.current.assign(buffer.begin(), end);
        }
    } else {
        const BOOL result = SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0,
            const_cast<wchar_t*>(intent.target.c_str()), SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
        out.value = static_cast<uint32_t>(result); out.last_error = result ? ERROR_SUCCESS : GetLastError();
    }
}
class ObservedWallpaper final : public IObservedWallpaperRemoval {
    WallpaperObserver observer_;
    WallpaperApiProvider api_;
    WallpaperDesktopProvider desktop_provider_;
    mutable std::mutex mutex_;
    std::atomic<bool> closed_{false};
    WallpaperDesktopContext original_;
    std::wstring baseline_, live_;
    uint64_t sequence_ = 0;
    bool initialized_ = false, unknown_ = false, observer_failed_ = false, calling_ = false;
    bool required_ = false, restored_ = false, external_ = false;
    std::optional<WallpaperIntent> unsent_;
    std::optional<WallpaperResult> unsaved_;
    std::string error_;

    WallpaperObjectCleanupStatus status_locked() const {
        return {true, !unknown_ && !observer_failed_, closed_.load(), required_, restored_, external_, calling_,
            observer_.object_id, error_, original_, sequence_};
    }
    bool recover() {
        if (unknown_) return false;
        try { if (unsent_) observer_.not_submitted(*unsent_); } catch (...) {}
        if (unsaved_ && !remember_result(*unsaved_)) return false;
        try { if (unsaved_) observer_.complete(*unsaved_); } catch (...) {}
        bool known = false;
        try { known = observer_.recover_cleanup(sequence_); } catch (...) {}
        observer_failed_ = !known;
        if (known) { unsent_.reset(); unsaved_.reset(); error_.clear(); }
        else error_ = "original wallpaper API outcome is not reconciled";
        return known;
    }
    bool remember_result(const WallpaperResult& result) {
        try {
            if (result.return_value) {
                if (result.api == WallpaperApi::Capture) baseline_ = result.current;
                if (result.api == WallpaperApi::QueryCurrent) {
                    live_ = result.current;
                    restored_ = required_ && live_ == baseline_;
                    external_ = required_ && !live_.empty() && !restored_;
                }
            }
            return true;
        } catch (...) {
            closed_ = observer_failed_ = true; error_ = "original wallpaper return is retained but its state could not be applied";
            return false;
        }
    }
    bool call(WallpaperApi api, const std::wstring& target, bool cleanup) {
        if (unknown_ || observer_failed_ || sequence_ == UINT64_MAX || (!cleanup && closed_)) return false;
        WallpaperIntent intent;
        WallpaperApiReturn raw; std::vector<wchar_t> buffer;
        try {
            intent = {observer_.object_id, original_, 0, api, target, cleanup};
            if (!api_ && (api == WallpaperApi::Capture || api == WallpaperApi::QueryCurrent)) {
                buffer.resize(32768, L'\0'); raw.current.reserve(32768);
            }
        } catch (...) {
            closed_ = true; error_ = "wallpaper native buffers/arguments could not be prepared before any API intent"; return false;
        }
        intent.sequence = ++sequence_;
        WallpaperDesktopContext current; std::string identity_error; bool allowed = false;
        try { allowed = desktop_provider_(current, &identity_error) && current == original_ && observer_.prepare(intent); } catch (...) {}
        if (!cleanup && closed_) allowed = false;
        if (!allowed) {
            closed_ = observer_failed_ = true; unsent_ = intent;
            error_ = "wallpaper intent was not durably authorized on its original desktop";
            try { observer_.not_submitted(intent); } catch (...) {}
            return false;
        }
        calling_ = true;
        // Once a setter has been invoked, FALSE may still have partial effects.
        // The same backend must query and restore even after a failed Remove.
        if (api == WallpaperApi::Remove) required_ = true;
        if (api == WallpaperApi::Restore) restored_ = external_ = false;
        try { if (api_) raw = api_(intent); else native_api(intent, buffer, raw); }
        catch (...) {
            calling_ = false; unknown_ = closed_ = true;
            error_ = "original wallpaper backend did not return an API outcome"; return false;
        }
        calling_ = false;
        unsaved_ = WallpaperResult{intent.sequence, api, raw.value, raw.last_error, std::move(raw.current)};
        const auto& result = *unsaved_;
        if (!remember_result(result)) return false;
        bool saved = false; try { saved = observer_.complete(result); } catch (...) {}
        if (!saved) {
            closed_ = observer_failed_ = true; error_ = "original wallpaper API result was not durably saved"; return false;
        }
        const auto succeeded = result.return_value != 0;
        const auto last_error = result.last_error;
        unsaved_.reset();
        if (!succeeded) { error_ = "wallpaper API failed (error " + std::to_string(last_error) + ")"; return false; }
        error_.clear(); return true;
    }
public:
    ObservedWallpaper(WallpaperObserver observer, WallpaperApiProvider api, WallpaperDesktopProvider desktop)
        : observer_(std::move(observer)), api_(std::move(api)),
          desktop_provider_(desktop ? std::move(desktop) : capture_wallpaper_desktop) {}
    // Original durable evidence is preserved. There is no destructor fallback.
    ~ObservedWallpaper() override = default;
    void initialize(std::string* error) {
        std::lock_guard lock(mutex_);
        if (closed_) { if (error) *error = "wallpaper owner retired before initialization"; return; }
        bool prepared = false;
        try { if (desktop_provider_(original_, &error_)) prepared = observer_.prepare_owner(original_); } catch (...) {}
        if (!prepared) {
            closed_ = observer_failed_ = true; error_ = "wallpaper owner preparation was not durably authorized";
        } else {
            initialized_ = true;
            if (call(WallpaperApi::Capture, {}, false)) {
                if (baseline_.empty()) closed_ = true;
                else call(WallpaperApi::Remove, {}, false);
            } else closed_ = true;
        }
        if (error) *error = error_;
    }
    void retention_failed() {
        closed_ = true;
        std::lock_guard lock(mutex_); observer_failed_ = true;
        error_ = "wallpaper owner retention was not acknowledged before any API";
    }
    void close_admission() override { closed_ = true; }
    bool active() const override { std::lock_guard lock(mutex_); return required_ && !restored_ && !external_; }
    bool cleanup_pending() const override { return !durable_status().complete(); }
    bool restore_skipped() const override { std::lock_guard lock(mutex_); return external_; }
    WallpaperObjectCleanupStatus durable_status() const override {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (lock.owns_lock()) return status_locked();
        WallpaperObjectCleanupStatus pending;
        pending.observed = pending.calling = true; pending.ordinary_closed = closed_.load();
        pending.object_id = observer_.object_id; pending.error = "original wallpaper owner is still executing";
        return pending;
    }
    WallpaperObjectCleanupStatus durable_cleanup() override {
        closed_ = true;
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return durable_status();
        if (!recover()) return status_locked();
        if (!initialized_ || !required_ || restored_ || external_) return status_locked();
        if (!call(WallpaperApi::QueryCurrent, {}, true)) return status_locked();
        if (restored_ || external_) return status_locked();
        if (!call(WallpaperApi::Restore, baseline_, true)) return status_locked();
        call(WallpaperApi::QueryCurrent, {}, true);
        return status_locked();
    }
    bool restore(std::string* error) override {
        const auto status = durable_cleanup(); if (error) *error = status.error; return status.complete();
    }
};
}
WallpaperApiReturn invoke_wallpaper_api(const WallpaperIntent& intent) {
    std::vector<wchar_t> buffer;
    WallpaperApiReturn result;
    if (intent.api == WallpaperApi::Capture || intent.api == WallpaperApi::QueryCurrent) buffer.resize(32768, L'\0');
    native_api(intent, buffer, result);
    return result;
}
bool capture_wallpaper_desktop(WallpaperDesktopContext& out, std::string* error) {
    if (error) error->clear(); out = {};
    // A thread impersonating someone else cannot reuse the process SID as its
    // wallpaper target identity. No token adoption is performed here.
    HANDLE token = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
        CloseHandle(token); if (error) *error = "wallpaper calls require the original non-impersonating desktop owner"; return false;
    }
    if (GetLastError() != ERROR_NO_TOKEN) { if (error) *error = "wallpaper thread token cannot be verified"; return false; }
    ControlCleanupContext process; BlockInputThreadContext thread;
    if (!capture_control_cleanup_process(process, error) || !capture_block_input_thread(thread, error)) return false;
    out = {process.process_id, process.os_session_id, process.process_created, process.store.owner_sid,
        thread.window_station, thread.desktop};
    return true;
}
std::shared_ptr<IObservedWallpaperRemoval> create_observed_wallpaper_removal(WallpaperObserver observer,
    std::string* error, WallpaperApiProvider api, WallpaperDesktopProvider desktop) {
    if (error) error->clear();
    if (observer.object_id.empty() || !observer.retain_original || !observer.prepare_owner || !observer.prepare ||
        !observer.not_submitted || !observer.complete || !observer.recover_cleanup) {
        if (error) *error = "wallpaper owner requires a complete durable observer"; return {};
    }
    auto backend = std::make_shared<ObservedWallpaper>(observer, std::move(api), std::move(desktop));
    bool retained = false; try { retained = observer.retain_original(backend); } catch (...) {}
    if (!retained) { backend->retention_failed(); if (error) *error = backend->durable_status().error; return backend; }
    backend->initialize(error); return backend;
}
}
