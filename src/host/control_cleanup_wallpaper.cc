#define NOMINMAX
#include "chast/control_cleanup_wallpaper.h"
#include <algorithm>
#include <mutex>

namespace chast {
namespace {
using Bytes = std::vector<uint8_t>;
constexpr uint64_t kParent = 28;
bool fail(std::string* error, const char* message) { if (error) *error = message; return false; }
void number(Bytes& b, uint64_t v, size_t width = 8) {
    for (size_t i = 0; i != width; ++i) b.push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void text(Bytes& b, const std::string& v) { number(b, v.size(), 2); b.insert(b.end(), v.begin(), v.end()); }
void path(Bytes& b, const std::wstring& v) { number(b, v.size(), 2); for (auto c : v) number(b, static_cast<uint16_t>(c), 2); }
bool id_ok(const std::string& v) {
    return v.size() == 32 && std::all_of(v.begin(), v.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
bool name_ok(const std::string& v) { return !v.empty() && v.size() <= 512 && v.find('\0') == std::string::npos; }
bool desktop_ok(const WallpaperDesktopContext& d) {
    return d.process_id && d.process_created && name_ok(d.owner_sid) && name_ok(d.window_station) && name_ok(d.desktop);
}
void desktop(Bytes& b, const WallpaperDesktopContext& d) {
    number(b, d.process_id, 4); number(b, d.os_session_id, 4); number(b, d.process_created);
    text(b, d.owner_sid); text(b, d.window_station); text(b, d.desktop);
}
bool path_ok(const std::wstring& v) {
    // A single exact UTF-16 path and the locator must fit CCJ1's 32 KiB payload.
    if (v.size() > 15000) return false;
    for (size_t i = 0; i != v.size(); ++i) {
        const auto c = static_cast<uint32_t>(v[i]);
        if (!c || c > 0xffff || (c >= 0xdc00 && c <= 0xdfff)) return false;
        if (c >= 0xd800 && c <= 0xdbff) {
            if (++i == v.size() || v[i] < 0xdc00 || v[i] > 0xdfff) return false;
        }
    }
    return true;
}
bool api_ok(WallpaperApi a) { return a >= WallpaperApi::Capture && a <= WallpaperApi::Restore; }
bool query(WallpaperApi a) { return a == WallpaperApi::Capture || a == WallpaperApi::QueryCurrent; }
Bytes proof(const std::string& id, uint64_t sequence, bool required, bool restored, bool external) {
    Bytes b{'C', 'W', 'P', '2'}; b.insert(b.end(), id.begin(), id.end()); number(b, sequence);
    number(b, required, 1); number(b, restored, 1); number(b, external, 1); return b;
}
}
bool encode_control_cleanup_wallpaper_intent(const WallpaperIntent& i, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!id_ok(i.object_id) || !desktop_ok(i.desktop) || !i.sequence || !api_ok(i.api) || !path_ok(i.target) ||
        i.cleanup != (i.api == WallpaperApi::QueryCurrent || i.api == WallpaperApi::Restore) ||
        (i.api == WallpaperApi::Restore ? i.target.empty() : !i.target.empty()))
        return fail(error, "wallpaper intent does not describe an exact original desktop/API boundary");
    Bytes b{'C', 'W', 'I', '1'}; b.insert(b.end(), i.object_id.begin(), i.object_id.end()); desktop(b, i.desktop);
    number(b, i.sequence); number(b, static_cast<uint8_t>(i.api), 1); number(b, i.cleanup, 1); path(b, i.target);
    out.swap(b); return true;
}
bool encode_control_cleanup_wallpaper_result(const WallpaperResult& r, Bytes& out, std::string* error) {
    if (error) error->clear(); out.clear();
    if (!r.sequence || !api_ok(r.api) || (r.return_value && r.last_error) || !path_ok(r.current) ||
        ((!query(r.api) || !r.return_value) && !r.current.empty()))
        return fail(error, "wallpaper result does not contain the original BOOL/error/query output");
    Bytes b{'C', 'W', 'R', '1'}; number(b, r.sequence); number(b, static_cast<uint8_t>(r.api), 1);
    number(b, r.return_value, 4); number(b, r.last_error, 4); path(b, r.current); out.swap(b); return true;
}
namespace {
struct WallpaperReader {
    const Bytes& bytes;
    size_t at = 0;
    bool good = true;
    uint64_t number(size_t width) {
        if (width > 8 || at > bytes.size() || bytes.size() - at < width) { good = false; return 0; }
        uint64_t value = 0;
        for (size_t i = 0; i < width; ++i) value |= uint64_t(bytes[at++]) << (8 * i);
        return value;
    }
    std::string text(size_t maximum) {
        const auto length = number(2);
        if (!good || length > maximum || at > bytes.size() || bytes.size() - at < length) { good = false; return {}; }
        std::string value(bytes.begin() + at, bytes.begin() + at + static_cast<size_t>(length));
        at += static_cast<size_t>(length);
        if (value.find('\0') != std::string::npos) good = false;
        return value;
    }
    std::wstring path() {
        const auto length = number(2);
        if (!good || length > 15000 || length > (bytes.size() - std::min(at, bytes.size())) / 2) { good = false; return {}; }
        std::wstring value; value.reserve(static_cast<size_t>(length));
        for (uint64_t i = 0; i < length; ++i) value.push_back(static_cast<wchar_t>(number(2)));
        return good ? value : std::wstring{};
    }
    bool tag(const char* value) {
        if (at > bytes.size() || bytes.size() - at < 4 || !std::equal(bytes.begin() + at, bytes.begin() + at + 4, value)) {
            good = false; return false;
        }
        at += 4; return true;
    }
    bool done() const { return good && at == bytes.size(); }
};
}
bool decode_control_cleanup_wallpaper_intent(const Bytes& data, WallpaperIntent& out, std::string* error) {
    if (error) error->clear(); out = {};
    WallpaperReader r{data};
    if (!r.tag("CWI1")) return fail(error, "wallpaper intent tag is invalid");
    constexpr size_t object_id_size = 32;
    if (r.at > data.size() || data.size() - r.at < object_id_size) return fail(error, "wallpaper intent object ID is truncated");
    out.object_id.assign(data.begin() + r.at, data.begin() + r.at + object_id_size); r.at += object_id_size;
    out.desktop.process_id = static_cast<uint32_t>(r.number(4));
    out.desktop.os_session_id = static_cast<uint32_t>(r.number(4));
    out.desktop.process_created = r.number(8);
    out.desktop.owner_sid = r.text(512); out.desktop.window_station = r.text(512); out.desktop.desktop = r.text(512);
    out.sequence = r.number(8); out.api = static_cast<WallpaperApi>(r.number(1));
    out.cleanup = r.number(1) != 0; out.target = r.path();
    Bytes canonical;
    if (!r.done() || !encode_control_cleanup_wallpaper_intent(out, canonical, error) || canonical != data)
        return fail(error, "wallpaper intent is malformed or non-canonical");
    return true;
}
bool decode_control_cleanup_wallpaper_result(const Bytes& data, WallpaperResult& out, std::string* error) {
    if (error) error->clear(); out = {};
    WallpaperReader r{data};
    if (!r.tag("CWR1")) return fail(error, "wallpaper result tag is invalid");
    out.sequence = r.number(8); out.api = static_cast<WallpaperApi>(r.number(1));
    out.return_value = static_cast<uint32_t>(r.number(4)); out.last_error = static_cast<uint32_t>(r.number(4));
    out.current = r.path(); Bytes canonical;
    if (!r.done() || !encode_control_cleanup_wallpaper_result(out, canonical, error) || canonical != data)
        return fail(error, "wallpaper result is malformed or non-canonical");
    return true;
}
struct ControlCleanupWallpaperJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    ControlCleanupContext context;
    uint64_t resource = 0, sequence = 0;
    std::string object;
    WallpaperDesktopContext origin;
    WallpaperIntent intent;
    Bytes preparation, intent_data, result_data;
    std::wstring baseline, live;
    bool bound = false, preparation_attempted = false, preparation_ack = false;
    bool pending = false, authorized = false, failed = false, fatal = false, retiring = false, verified = false;
    bool captured = false, required = false, live_known = false, restored = false, external = false;
    mutable std::mutex mutex;

    bool snapshot(ControlCleanupResource& out, bool& exists, std::string* error) {
        if (error) error->clear(); exists = false;
        if (journal->requires_reopen() && !journal->reconcile(error)) return false;
        const auto sessions = journal->sessions();
        const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context; });
        if (s == sessions.end()) return fail(error, "original wallpaper session context disappeared");
        const auto r = std::find_if(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; });
        if (r == s->resources.end()) return true;
        if (r->kind != ControlCleanupResourceKind::Wallpaper || r->prepared != preparation)
            return fail(error, "wallpaper preparation conflicts with its durable original locator");
        out = *r; exists = true; return true;
    }
    bool retire(std::string* error) {
        ControlCleanupResource r; bool exists;
        if (!snapshot(r, exists, error)) return false;
        if (!exists) {
            if (preparation_ack || sequence) return fail(error, "wallpaper original preparation disappeared");
            retiring = true; if (!bound) verified = true; return true;
        }
        if (r.disposition == ControlCleanupDisposition::Abandoned) return fail(error, "abandoned wallpaper cannot become verified");
        if (r.disposition == ControlCleanupDisposition::Open && !journal->retire(context.session_id, resource, error)) return false;
        retiring = true; return true;
    }
    bool valid_next(const WallpaperIntent& i, Bytes& data, std::string* error) const {
        if (!bound || !preparation_ack || i.object_id != object || i.desktop != origin || pending ||
            i.sequence != sequence + 1 || !encode_control_cleanup_wallpaper_intent(i, data, error)) return false;
        switch (i.api) {
        case WallpaperApi::Capture: return !sequence && !required;
        case WallpaperApi::Remove: return captured && !baseline.empty() && !required;
        case WallpaperApi::QueryCurrent: return required;
        case WallpaperApi::Restore: return required && live_known && live.empty() && i.target == baseline;
        }
        return false;
    }
};
ControlCleanupWallpaperJournal::ControlCleanupWallpaperJournal(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
ControlCleanupWallpaperJournal::~ControlCleanupWallpaperJournal() = default;
std::shared_ptr<ControlCleanupWallpaperJournal> ControlCleanupWallpaperJournal::allocate(std::shared_ptr<ControlCleanupJournal> journal,
    const ControlCleanupContext& context, uint64_t resource, std::string* error) {
    if (error) error->clear();
    if (!journal || resource < 64) { fail(error, "wallpaper requires an original actual resource ID"); return {}; }
    const auto sessions = journal->sessions();
    const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context && !s.ended; });
    if (s == sessions.end() || std::any_of(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; }) ||
        std::none_of(s->resources.begin(), s->resources.end(), [](const auto& r) {
            return r.id == kParent && r.kind == ControlCleanupResourceKind::Wallpaper && r.disposition == ControlCleanupDisposition::Open &&
                r.effect_pending && r.effect_sequence == 1 && r.effect_intent == Bytes({'C', 'S', 'I', '1', 12});
        })) { fail(error, "wallpaper has no active original application scope"); return {}; }
    auto p = std::make_unique<Impl>(); p->journal = std::move(journal); p->context = context; p->resource = resource;
    p->object = generate_control_cleanup_id();
    if (!id_ok(p->object)) { fail(error, "cannot generate a wallpaper object nonce"); return {}; }
    return std::shared_ptr<ControlCleanupWallpaperJournal>(new ControlCleanupWallpaperJournal(std::move(p)));
}
WallpaperObserver ControlCleanupWallpaperJournal::observer() {
    auto self = shared_from_this();
    return {impl_->object, {}, [self](const auto& d) { return self->prepare_owner(d); },
        [self](const auto& i) { return self->prepare(i); }, [self](const auto& i) { return self->not_submitted(i); },
        [self](const auto& r) { return self->complete(r); }, [self](uint64_t seq) { return self->recover_cleanup(seq); }};
}
bool ControlCleanupWallpaperJournal::bind_original() {
    std::lock_guard lock(impl_->mutex);
    if (impl_->bound || impl_->retiring || impl_->verified) return false;
    impl_->bound = true; return true;
}
bool ControlCleanupWallpaperJournal::prepare_owner(const WallpaperDesktopContext& d) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->bound || impl_->retiring || impl_->preparation_attempted || !desktop_ok(d)) return false;
    WallpaperDesktopContext actual; std::string error;
    if (!capture_wallpaper_desktop(actual, &error) || d != actual ||
        d.process_id != impl_->context.process_id || d.process_created != impl_->context.process_created ||
        d.os_session_id != impl_->context.os_session_id || d.owner_sid != impl_->context.store.owner_sid) return false;
    impl_->preparation_attempted = true; impl_->origin = d;
    impl_->preparation = {'C', 'W', 'L', '1'}; number(impl_->preparation, kParent);
    impl_->preparation.insert(impl_->preparation.end(), impl_->object.begin(), impl_->object.end()); desktop(impl_->preparation, d);
    impl_->preparation_ack = impl_->journal->prepare_with_cleanup(impl_->context.session_id, impl_->resource,
        ControlCleanupResourceKind::Wallpaper, impl_->preparation, 64, &error);
    return impl_->preparation_ack;
}
bool ControlCleanupWallpaperJournal::prepare(const WallpaperIntent& i) {
    std::lock_guard lock(impl_->mutex); Bytes data; std::string error;
    if (impl_->failed || impl_->fatal || impl_->verified) return false;
    if (!impl_->valid_next(i, data, &error)) { impl_->fatal = true; return false; }
    impl_->intent = i; impl_->intent_data = std::move(data); impl_->result_data.clear();
    impl_->sequence = i.sequence; impl_->pending = true; impl_->authorized = false;
    if (impl_->retiring && !i.cleanup) { impl_->failed = true; return false; }
    if (i.cleanup && !impl_->retiring) { impl_->fatal = true; return false; }
    const bool saved = i.cleanup ? impl_->journal->cleanup_intent(impl_->context.session_id, impl_->resource, i.sequence, impl_->intent_data, &error) :
        impl_->journal->effect_intent(impl_->context.session_id, impl_->resource, i.sequence, impl_->intent_data, &error);
    if (!saved) { impl_->failed = true; return false; }
    impl_->authorized = true; return true;
}
bool ControlCleanupWallpaperJournal::not_submitted(const WallpaperIntent& i) {
    std::lock_guard lock(impl_->mutex); Bytes data; std::string error;
    if (impl_->fatal || impl_->verified || !impl_->bound || i.object_id != impl_->object || i.desktop != impl_->origin ||
        !encode_control_cleanup_wallpaper_intent(i, data, &error)) return false;
    if (i.sequence == impl_->sequence) {
        if (data != impl_->intent_data || !impl_->result_data.empty() || (!impl_->pending && impl_->authorized)) { impl_->fatal = true; return false; }
    } else {
        if (impl_->failed || !impl_->valid_next(i, data, &error)) { impl_->fatal = true; return false; }
        impl_->intent = i; impl_->intent_data = std::move(data); impl_->result_data.clear(); impl_->sequence = i.sequence; impl_->pending = true;
    }
    impl_->authorized = false; impl_->failed = true; return true;
}
bool ControlCleanupWallpaperJournal::complete(const WallpaperResult& r) {
    std::lock_guard lock(impl_->mutex); Bytes data; std::string error;
    if (impl_->failed || impl_->fatal || impl_->verified) return false;
    if (r.sequence != impl_->sequence || r.api != impl_->intent.api || !encode_control_cleanup_wallpaper_result(r, data, &error)) {
        impl_->fatal = true; return false;
    }
    if (!impl_->pending) {
        if (data != impl_->result_data) { impl_->fatal = true; return false; }
        ControlCleanupResource recorded; bool exists;
        return impl_->snapshot(recorded, exists, &error) && exists && !recorded.effect_pending && !recorded.effect_not_submitted &&
            recorded.effect_sequence == r.sequence && recorded.effect_intent == impl_->intent_data && recorded.effect_result == data;
    }
    if (!impl_->authorized || (!impl_->result_data.empty() && impl_->result_data != data)) { impl_->fatal = true; return false; }
    impl_->result_data = std::move(data);
    if (r.api == WallpaperApi::Capture && r.return_value) { impl_->baseline = r.current; impl_->captured = true; }
    if (r.api == WallpaperApi::Remove) impl_->required = true;
    if (r.api == WallpaperApi::Restore) impl_->live_known = impl_->restored = impl_->external = false;
    if (r.api == WallpaperApi::QueryCurrent) {
        impl_->live_known = r.return_value != 0;
        if (r.return_value) {
            impl_->live = r.current; impl_->restored = r.current == impl_->baseline;
            impl_->external = !r.current.empty() && !impl_->restored;
        }
    }
    if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, r.sequence, impl_->result_data, &error)) {
        impl_->failed = true; return false;
    }
    impl_->pending = false; return true;
}
bool ControlCleanupWallpaperJournal::begin_retirement(std::string* error) { std::lock_guard lock(impl_->mutex); return impl_->retire(error); }
bool ControlCleanupWallpaperJournal::recover_cleanup(uint64_t sequence) {
    std::lock_guard lock(impl_->mutex); std::string error;
    if (impl_->fatal || sequence != impl_->sequence || !impl_->retire(&error)) return false;
    ControlCleanupResource r; bool exists;
    if (!impl_->snapshot(r, exists, &error)) return false;
    if (!exists) return impl_->retiring && !impl_->preparation_ack && !sequence;
    const auto conflict = [&] { impl_->fatal = true; return false; };
    if (!sequence) { if (r.effect_sequence || r.effect_pending) return conflict(); }
    else if (!impl_->authorized) {
        if (r.effect_sequence == sequence && !r.effect_pending) {
            if (!r.effect_not_submitted || r.effect_intent != impl_->intent_data) return conflict();
        } else {
            if (r.effect_pending ? (r.effect_sequence != sequence || r.effect_intent != impl_->intent_data) : r.effect_sequence + 1 != sequence) return conflict();
            if (!impl_->journal->effect_not_submitted(impl_->context.session_id, impl_->resource, sequence, impl_->intent_data, &error)) return false;
        }
    } else {
        if (impl_->result_data.empty()) return false;
        if (r.effect_sequence != sequence || r.effect_intent != impl_->intent_data || r.effect_not_submitted) return conflict();
        if (r.effect_pending) {
            if (!impl_->journal->effect_result(impl_->context.session_id, impl_->resource, sequence, impl_->result_data, &error)) return false;
        } else if (r.effect_result != impl_->result_data) return conflict();
    }
    impl_->pending = impl_->failed = false; return true;
}
bool ControlCleanupWallpaperJournal::complete_retirement(const WallpaperObjectCleanupStatus& s, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->retiring || !impl_->bound || !s.complete() || s.object_id != impl_->object || s.api_sequence != impl_->sequence ||
        impl_->pending || impl_->failed || impl_->fatal || (impl_->preparation_attempted && s.desktop != impl_->origin) ||
        s.restoration_required != impl_->required || s.restored != impl_->restored || s.external_change != impl_->external ||
        (impl_->required && (!impl_->live_known || (!impl_->restored && !impl_->external))))
        return fail(error, "original wallpaper has not proved its saved API outcomes and live restoration");
    ControlCleanupResource r; bool exists;
    if (!impl_->snapshot(r, exists, error)) return false;
    if (!exists) { impl_->verified = true; return true; } // retained, but no preparation/query/set was published
    if (r.effect_pending || r.effect_sequence != impl_->sequence) return false;
    const auto data = proof(impl_->object, impl_->sequence, impl_->required, impl_->restored, impl_->external);
    if (r.disposition == ControlCleanupDisposition::Verified) {
        if (r.retirement_evidence != data) return fail(error, "wallpaper terminal proof conflicts with its original outcome");
    } else if (!impl_->journal->verify(impl_->context.session_id, impl_->resource, data, error)) return false;
    impl_->verified = true; return true;
}
bool ControlCleanupWallpaperJournal::retire_unused(std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->bound || impl_->sequence || impl_->pending || impl_->fatal) return fail(error, "bound wallpaper cannot claim an unused factory");
    return impl_->retire(error) && impl_->verified;
}
bool ControlCleanupWallpaperJournal::verified() const { std::lock_guard lock(impl_->mutex); return impl_->verified; }
const std::string& ControlCleanupWallpaperJournal::object_id() const { return impl_->object; }
uint64_t ControlCleanupWallpaperJournal::resource_id() const { return impl_->resource; }
const ControlCleanupContext& ControlCleanupWallpaperJournal::context() const { return impl_->context; }
std::shared_ptr<ControlCleanupJournal> ControlCleanupWallpaperJournal::store() const { return impl_->journal; }

struct ControlCleanupWallpaperLeaseJournal::Impl {
    std::shared_ptr<ControlCleanupJournal> journal;
    std::shared_ptr<ControlCleanupWallpaperJournal> baseline;
    ControlCleanupContext context;
    uint64_t resource = 0, sequence = 0, before = 0, generation = 0;
    std::string lease;
    Bytes preparation, intent, result;
    bool bound = false, preparation_attempted = false, preparation_ack = false;
    bool retiring = false, pending = false, authorized = false, veto = false, fatal = false, verified = false;
    bool acquiring = false, acquired = false, released = false, last = false;
    mutable std::mutex mutex;
    bool snapshot(ControlCleanupResource& out, bool& exists, std::string* error) {
        exists = false;
        if (journal->requires_reopen() && !journal->reconcile(error)) return false;
        const auto sessions = journal->sessions();
        const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context; });
        if (s == sessions.end()) return fail(error, "original wallpaper lease context disappeared");
        const auto r = std::find_if(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; });
        if (r == s->resources.end()) return true;
        if (r->kind != ControlCleanupResourceKind::Wallpaper || r->prepared != preparation)
            return fail(error, "wallpaper lease preparation conflicts with its original baseline/context");
        out = *r; exists = true; return true;
    }
    bool retire(std::string* error) {
        ControlCleanupResource r; bool exists;
        if (!snapshot(r, exists, error)) return false;
        if (!exists) {
            if (preparation_ack || sequence) return fail(error, "wallpaper lease lost its original published preparation");
            retiring = true; if (!bound) verified = true; return true;
        }
        if (r.disposition == ControlCleanupDisposition::Abandoned) return fail(error, "abandoned wallpaper lease cannot become verified");
        if (r.disposition == ControlCleanupDisposition::Open && !journal->retire(context.session_id, resource, error)) return false;
        retiring = true; return true;
    }
    bool replay_effect(std::string* error) {
        ControlCleanupResource r; bool exists;
        if (!snapshot(r, exists, error)) return false;
        if (!sequence) return !exists || (!r.effect_sequence && !r.effect_pending);
        if (!exists) return fail(error, "wallpaper lease effect has no original preparation");
        if (veto) {
            if (r.effect_sequence == sequence && !r.effect_pending) {
                if (!r.effect_not_submitted || r.effect_intent != intent) return fail(error, "wallpaper lease veto conflicts with saved history");
            } else {
                if (r.effect_pending ? (r.effect_sequence != sequence || r.effect_intent != intent) : r.effect_sequence + 1 != sequence)
                    return fail(error, "wallpaper lease veto sequence conflicts with saved history");
                if (!journal->effect_not_submitted(context.session_id, resource, sequence, intent, error)) return false;
            }
        } else {
            if (result.empty()) return fail(error, "original wallpaper lease has not returned its actual counter outcome");
            if (r.effect_sequence != sequence || r.effect_intent != intent || r.effect_not_submitted)
                return fail(error, "wallpaper lease result conflicts with its original intent");
            if (r.effect_pending) { if (!journal->effect_result(context.session_id, resource, sequence, result, error)) return false; }
            else if (r.effect_result != result) return fail(error, "wallpaper lease original result was replaced");
        }
        pending = false; return true;
    }
};
ControlCleanupWallpaperLeaseJournal::ControlCleanupWallpaperLeaseJournal(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
ControlCleanupWallpaperLeaseJournal::~ControlCleanupWallpaperLeaseJournal() = default;
std::shared_ptr<ControlCleanupWallpaperLeaseJournal> ControlCleanupWallpaperLeaseJournal::allocate(std::shared_ptr<ControlCleanupJournal> journal,
    const ControlCleanupContext& context, uint64_t resource, std::string* error) {
    if (error) error->clear();
    if (!journal || resource < 64) { fail(error, "wallpaper lease requires an original actual resource ID"); return {}; }
    const auto sessions = journal->sessions();
    const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == context && !s.ended; });
    if (s == sessions.end() || std::any_of(s->resources.begin(), s->resources.end(), [&](const auto& r) { return r.id == resource; }) ||
        std::none_of(s->resources.begin(), s->resources.end(), [](const auto& r) {
            return r.id == kParent && r.kind == ControlCleanupResourceKind::Wallpaper && r.disposition == ControlCleanupDisposition::Open &&
                r.effect_pending && r.effect_sequence == 1 && r.effect_intent == Bytes({'C', 'S', 'I', '1', 12});
        })) { fail(error, "wallpaper lease has no active original application scope"); return {}; }
    auto p = std::make_unique<Impl>(); p->journal = std::move(journal); p->context = context; p->resource = resource;
    p->lease = generate_control_cleanup_id();
    if (!id_ok(p->lease)) { fail(error, "cannot generate original wallpaper lease nonce"); return {}; }
    return std::shared_ptr<ControlCleanupWallpaperLeaseJournal>(new ControlCleanupWallpaperLeaseJournal(std::move(p)));
}
bool ControlCleanupWallpaperLeaseJournal::bind_original() {
    std::lock_guard lock(impl_->mutex);
    if (impl_->bound || impl_->retiring || impl_->verified) return false;
    impl_->bound = true; return true;
}
bool ControlCleanupWallpaperLeaseJournal::publish_preparation(std::shared_ptr<ControlCleanupWallpaperJournal> baseline, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->bound || impl_->retiring || impl_->preparation_attempted || !baseline || baseline->store() != impl_->journal || baseline->verified())
        return fail(error, "wallpaper lease cannot adopt an unavailable or foreign baseline");
    if (impl_->journal->requires_reopen() && !impl_->journal->reconcile(error)) return false;
    const auto sessions = impl_->journal->sessions(); const auto& original = baseline->context();
    const auto s = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == original && !s.ended; });
    if (s == sessions.end() || original.runtime_id != impl_->context.runtime_id || original.store != impl_->context.store ||
        original.process_id != impl_->context.process_id || original.process_created != impl_->context.process_created ||
        original.os_session_id != impl_->context.os_session_id ||
        std::none_of(s->resources.begin(), s->resources.end(), [&](const auto& r) {
            return r.id == baseline->resource_id() && r.kind == ControlCleanupResourceKind::Wallpaper &&
                r.disposition == ControlCleanupDisposition::Open && r.prepared.size() >= 44 &&
                std::equal(r.prepared.begin(), r.prepared.begin() + 4, Bytes({'C', 'W', 'L', '1'}).begin()) &&
                std::equal(baseline->object_id().begin(), baseline->object_id().end(), r.prepared.begin() + 12);
        })) return fail(error, "shared wallpaper baseline has no original live process/preparation");
    Bytes b{'C', 'W', 'S', '1'}; number(b, kParent); text(b, impl_->lease); text(b, baseline->object_id());
    number(b, baseline->resource_id()); text(b, original.store.host_id); text(b, original.store.host_fingerprint); text(b, original.store.owner_sid);
    text(b, original.runtime_id); text(b, original.session_id); number(b, original.connection_id); text(b, original.subject);
    b.insert(b.end(), original.revision.begin(), original.revision.end()); number(b, original.policy_serial);
    number(b, original.os_session_id, 4); number(b, original.process_id, 4); number(b, original.process_created);
    impl_->baseline = std::move(baseline); impl_->preparation = std::move(b); impl_->preparation_attempted = true;
    impl_->preparation_ack = impl_->journal->prepare_with_cleanup(impl_->context.session_id, impl_->resource,
        ControlCleanupResourceKind::Wallpaper, impl_->preparation, 16, error);
    return impl_->preparation_ack;
}
bool ControlCleanupWallpaperLeaseJournal::prepare_effect(bool acquire, uint64_t count, uint64_t generation, uint64_t& sequence, std::string* error) {
    std::lock_guard lock(impl_->mutex); sequence = impl_->sequence;
    if (!impl_->bound || !impl_->preparation_ack || impl_->fatal || impl_->verified || impl_->pending || impl_->sequence == UINT64_MAX ||
        !generation || (acquire ? (impl_->retiring || impl_->sequence || count == UINT64_MAX) : (!impl_->retiring || !impl_->acquired || impl_->released || !count)))
        return fail(error, "wallpaper lease counter effect is not permitted in its original state");
    impl_->acquiring = acquire; impl_->before = count; impl_->generation = generation;
    impl_->intent = {'C', 'W', 'A', '1'}; text(impl_->intent, impl_->lease); text(impl_->intent, impl_->baseline->object_id());
    number(impl_->intent, acquire, 1); number(impl_->intent, count); number(impl_->intent, generation);
    impl_->result.clear(); impl_->pending = true; impl_->veto = impl_->authorized = false; sequence = ++impl_->sequence;
    const bool saved = acquire ? impl_->journal->effect_intent(impl_->context.session_id, impl_->resource, sequence, impl_->intent, error) :
        impl_->journal->cleanup_intent(impl_->context.session_id, impl_->resource, sequence, impl_->intent, error);
    impl_->authorized = saved; return saved;
}
bool ControlCleanupWallpaperLeaseJournal::observe_effect(uint64_t sequence, uint64_t before, uint64_t after, uint64_t generation, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->fatal || impl_->verified || impl_->veto || !impl_->authorized || sequence != impl_->sequence || before != impl_->before || generation != impl_->generation ||
        (impl_->acquiring ? (before == UINT64_MAX || after != before + 1) : (!before || after != before - 1)))
        return fail(error, "wallpaper lease result does not describe its exact original counter effect");
    Bytes b{'C', 'W', 'B', '1'}; number(b, impl_->acquiring, 1); number(b, before); number(b, after); number(b, generation);
    if (!impl_->result.empty() && impl_->result != b) { impl_->fatal = true; return fail(error, "wallpaper lease counter result conflicts with its original return"); }
    impl_->result = std::move(b);
    if (impl_->acquiring) impl_->acquired = true;
    else { impl_->released = true; impl_->last = after == 0; }
    return impl_->replay_effect(error);
}
bool ControlCleanupWallpaperLeaseJournal::not_submitted(uint64_t sequence, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->fatal || impl_->verified || sequence != impl_->sequence || !sequence || !impl_->pending || !impl_->result.empty())
        return fail(error, "returned wallpaper counter effect cannot be rewritten as not submitted");
    impl_->veto = true; impl_->authorized = false; return true;
}
bool ControlCleanupWallpaperLeaseJournal::recover(std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->fatal || !impl_->retire(error)) return false;
    return impl_->replay_effect(error);
}
bool ControlCleanupWallpaperLeaseJournal::begin_retirement(std::string* error) { std::lock_guard lock(impl_->mutex); return impl_->retire(error); }
bool ControlCleanupWallpaperLeaseJournal::complete_retirement(const WallpaperLeaseCleanupStatus& s, std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->bound || !impl_->retiring || impl_->fatal || impl_->pending || !s.complete() || s.lease_id != impl_->lease ||
        s.effect_sequence != impl_->sequence || s.acquired != impl_->acquired || (impl_->acquired && !impl_->released) ||
        (impl_->baseline && s.baseline_id != impl_->baseline->object_id()) || (impl_->last && (!impl_->baseline || !impl_->baseline->verified())))
        return fail(error, "wallpaper lease has not proved its own release and required original baseline completion");
    ControlCleanupResource r; bool exists;
    if (!impl_->snapshot(r, exists, error)) return false;
    if (!exists) { impl_->verified = true; return true; }
    if (r.effect_pending || r.effect_sequence != impl_->sequence) return false;
    Bytes b{'C', 'W', 'E', '2'}; text(b, impl_->lease); text(b, impl_->baseline ? impl_->baseline->object_id() : std::string{});
    number(b, impl_->sequence); number(b, impl_->acquired, 1); number(b, impl_->last, 1);
    if (r.disposition == ControlCleanupDisposition::Verified) {
        if (r.retirement_evidence != b) return fail(error, "wallpaper lease terminal evidence conflicts with its original result");
    } else if (!impl_->journal->verify(impl_->context.session_id, impl_->resource, b, error)) return false;
    impl_->verified = true; return true;
}
bool ControlCleanupWallpaperLeaseJournal::retire_unused(std::string* error) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->bound || impl_->sequence || impl_->preparation_attempted) return fail(error, "bound wallpaper lease cannot claim an unused factory");
    return impl_->retire(error) && impl_->verified;
}
bool ControlCleanupWallpaperLeaseJournal::verified() const { std::lock_guard lock(impl_->mutex); return impl_->verified; }
uint64_t ControlCleanupWallpaperLeaseJournal::resource_id() const { return impl_->resource; }
const std::string& ControlCleanupWallpaperLeaseJournal::lease_id() const { return impl_->lease; }
}
